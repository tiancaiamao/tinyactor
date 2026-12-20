#!/bin/bash
# test/run_inspect_tests.sh — P1-T1 inspect 协议骨架门。
#
# 编译 test/inspect/fixture.ta（import "tinyactor:lib/inspect" 的懒 dylib 服务端
# 夹具）成字节码，再让 test/inspect/driver.ta 用 lib/net + lib/json 经真实 UDS
# 走 JSON-RPC 行协议：describe 形状、-32601/-32602/-32603、半包、stop 后 EOF、
# 不调 stop 直接退出的收场钩子、serve 两次 -1、serve(fd)、忙拒 -32000。
# P1-T2 元数据面：proc.list / proc.info 的字段真值分布（wait_recv / wait_io /
# running）、名字表、分页（131 个 actor）、三个原语的正例与编译期负例、以及
# 「调度器被 ccall 卡住时仍能答」与「崩溃报告那一行带 actor 名」。
# P1-T2b 栈面：proc.stack 的帧序/64 帧截断/exact 真值（parked 冻结栈、RUNNING
# 与 WAIT_IO 只给元数据）、vm.dump 的分页与行形状、main 崩死后 DEAD actor 仍可
# 读栈（场景 9）、24 actor churn 下的并发站桩，以及 proc_stack 的编译期负例。
# P1-T3 内存账：heap.objects 的直方图/preview/top 夹住（场景 21）、RUNNING 只给
# exact:false（场景 22）、210k 对象撞预算提前收手（场景 24）、heap.stats 与
# proc.list 折出来的合计逐项对账 + vm.stats 同源校验、三个 TA 原语的正例与负例，
# 以及 heap_walk_hist 遇脏堆/撞预算的直证（test/inspect/walk_dirty_test.c）。
# P1-T3b：'oom 之后才 attach 的人读 oom.last（场景 23：最近一份 / 没发生过 /
# 名字带 " 与 \ 仍是一行合法 JSON / 收场窗 -32002 白名单里仍有它 / TA 原语正例）、
# 运行时拨 trace（场景 14：trace.set / trace.groups / trace.status，未知名 -32602、
# 一进程一次 -32000、收场后用 tools/trace_decode 解开且只有 sched 那六种事件），
# 以及 oom 报告缓冲按整行截断的直证（test/inspect/oom_report_test.c）。
# P1-T3c：serve_unix 的失败必须同步说真话且不占服务槽（场景 24，serve-unix-fail）；
# 上面那两条 C 层直证的二进制改由 Makefile 按变体建（INSPECT_CTESTS），脚本不再
# 猜对象目录与 -fsanitize 链接参数。
# 负例部分（spec L1-4）：错类型 / 多余参数必须被 tinyactor build 拒绝，输出含
# E0001/E0002；欠元数是合法部分应用，不作负例。
# P2-T5 profiler 四件套（prof.start / prof.dump / prof.stop / prof.status）：
# 会话基本面与拒绝表、只开 alloc 的取整夹取与分配采样、两张图同轮快照、
# --profile 已有的武装下 start 必拒，以及「整趟日志里不得有 profiler:」（每次
# inspect 会话自己不留痕；--profile 子进程那份既有的退出摘要被驱动挪进独立文件）。
#
# 脚本不写死 dylib 名：tavm 按编译期的 MOD_SUFFIX 懒装载对应变体，所以
# ASAN=1 / TSAN=1 构建跑的是同一份脚本。
set -u

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
# shellcheck source=test/lib.sh
. "$SCRIPT_DIR/lib.sh"

WORK="$(mktemp -d "${TMPDIR:-/tmp}/inspect_XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

TAVM="${TA_INSPECT_TAVM:-$PROJECT_DIR/tavm}"
FIXTURE="$WORK/fixture.tabc"

TOTAL=1

if ! "$PROJECT_DIR/tinyactor" build "$SCRIPT_DIR/inspect/fixture.ta" "$FIXTURE" \
    >"$WORK/fixture-build.log" 2>&1; then
  echo -e "${RED}❌ FAIL${NC} (fixture build failed)"
  sed 's/^/    | /' "$WORK/fixture-build.log" | tail -12
  FAILED=$((FAILED + 1))
  FAILED_TESTS+=("inspect (fixture build)")
  print_summary
  exit 1
fi

# 驱动只经 env 拿路径：socket 前缀放在 WORK 下（进程结束由 trap 清掉）。
# 前缀保持短，macOS 的 sun_path 只有 104 字节。
export TA_INSPECT_TAVM="$TAVM"
export TA_INSPECT_FIXTURE="$FIXTURE"
export TA_INSPECT_SOCK="$WORK/i.sock"
# trace 的解码器（场景 14 拿它验 sink 文件）：tools/trace_decode 是普通 C 目标，
# 不在 TEST_DEPS 里也手跑得了 —— 缺了就现建一次。
export TA_INSPECT_TRACE_DECODE="$PROJECT_DIR/tools/trace_decode"
[ -x "$TA_INSPECT_TRACE_DECODE" ] || make -C "$PROJECT_DIR" tools/trace_decode >/dev/null 2>&1

log="$WORK/driver.log"
# 用例起步就要起 20+ 个 fixture 子进程（stack-stuck / stack-dead 还要等 flock
# 冻池；heap / heapbig 要现攒 10 万 / 21 万个对象），都不是慢在计算上：
# 实测本机整趟 4.6s、树外 TSAN 副本 driver 49s（整脚本 79s）。默认 360s 是
# 按非 SAN 留的余量；sanitizer 变体再翻一番（eval-p3-t9a 在 TSAN + load 12–22
# 撞过 360s、第一条 PASS 都没打出来，重跑只要 49–95s）。显式值优先，便于
# 注入 timeout 路径做诊断检查。
if [ -n "${TA_INSPECT_TIMEOUT:-}" ]; then
  driver_timeout="$TA_INSPECT_TIMEOUT"
elif [ -n "${MOD_SUFFIX:-}" ]; then
  driver_timeout=900
else
  driver_timeout=360
fi
run_with_timeout "$driver_timeout" "$PROJECT_DIR/tinyactor" run "$SCRIPT_DIR/inspect/driver.ta" >"$log" 2>&1
status=$?
# driver 的用例行必须在 C 直证（run_ctest / crash-name）追加之前采：那之后
# 再 grep tail -1 拿到的永远是 "PASS - crash-name"，定位不到 driver 卡点。
driver_ran="$(grep -cE '^(PASS|FAIL) - ' "$log" 2>/dev/null || true)"
driver_pass="$(grep -cE '^PASS - ' "$log" 2>/dev/null || true)"
driver_last="$(grep -E '^(PASS|FAIL) - ' "$log" 2>/dev/null | tail -1 || true)"
# 超时也得说出「跑了哪些、卡在哪条」：driver 的 print 每条都 fflush，日志
# 上文就是已跑完的用例；只报 46 条 missing + 一条假 crash-name 没有定位价值。
if [ "$status" -eq 124 ]; then
  driver_msg="FAIL - driver-timeout (run_with_timeout ${driver_timeout}s 预算用尽，已跑完 ${driver_ran:-0} 条用例，最后完成：${driver_last:-无}；下一条就是卡点，细节见日志上文)"
  echo "$driver_msg" >>"$log"
  # 只有 driver.log 会被后续判据读，摘要只 tail 12 行会把这条挤掉；超时时
  # 同时打一份到外层日志，跑门的人不用翻临时目录就能看到卡在哪条。
  echo "$driver_msg" >&2
fi

# S12 的另一半：prof 那几趟会话下来，堆住的是 prof 文件、不是 stderr —— driver
# 那一趟（含 fixture 子进程的 stdout/stderr）里一个 "profiler:" 都不许有
# （--profile 那份既有的退出摘要，驱动已把它落到独立文件、不进这份日志）。
# 判在 C 直证之前：alloc_prof_test / prof_dump_test 自己也会起 --profile 子进程，
# 它们那份 prof_finish 摘要本来就打在 stderr 上（既有行为，不是 inspect 会话）。
if grep -qF "profiler:" "$log"; then
  echo "FAIL - prof-silent (profiler: leaked into the log)" >>"$log"
else
  echo "PASS - prof-silent" >>"$log"
fi

cases="describe-shape unknown-method params-error garbage-line half-packet stop-eof
       exit-without-stop serve-twice serve-fd serve-unix-fail busy-reject proc-meta
       proc-paging proc-prims proc-stuck proc-stack vm-dump stack-dead stack-churn
       heap-objects heap-trunc heap-stats heap-prims
       oom-none oom-last oom-stopping oom-prims trace-rpc trace-live
       prof-rpc prof-alloc prof-both prof-args prof-race prof-stop-pending
       reject-serve-unix-type reject-stop-arg reject-serve-unix-arity
       reject-inspect-name-type reject-inspect-procs-type
       reject-inspect-proc-info-type reject-inspect-name-arity
       reject-inspect-proc-stack-type reject-inspect-heap-objects-type
       reject-inspect-heap-objects-top-type walk-dirty crash-name oom-report
       proc-meta-c meta-canon name-scaling"
missing=""
# 编译期负例（spec L1-4）：build 必须失败且诊断含 E0001/E0002。
for pair in bad-serve-unix-type:reject-serve-unix-type \
            bad-stop-arg:reject-stop-arg \
            bad-serve-unix-arity:reject-serve-unix-arity \
            bad-inspect-name-type:reject-inspect-name-type \
            bad-inspect-procs-type:reject-inspect-procs-type \
            bad-inspect-proc-info-type:reject-inspect-proc-info-type \
            bad-inspect-proc-stack-type:reject-inspect-proc-stack-type \
            bad-inspect-name-arity:reject-inspect-name-arity \
            bad-inspect-heap-objects-type:reject-inspect-heap-objects-type \
            bad-inspect-heap-objects-top-type:reject-inspect-heap-objects-top-type; do
  f="${pair%%:*}"
  label="${pair#*:}"
  if "$PROJECT_DIR/tinyactor" build "$SCRIPT_DIR/inspect/$f.ta" "$WORK/$f.tabc" \
      >"$WORK/$f.log" 2>&1; then
    echo "FAIL - $label (build unexpectedly succeeded)" >>"$log"
  elif grep -qE 'E0001|E0002' "$WORK/$f.log"; then
    echo "PASS - $label" >>"$log"
  else
    echo "FAIL - $label (no E0001/E0002 diagnostic)" >>"$log"
  fi
done

# heap_walk_hist 遇脏堆 / 撞预算的直证（场景 21/24 的 truncated 出口；「arena
# 里只有半个对象」在 TA 侧造不出来）与 'oom 报告缓冲按整行截断的直证（> 8 KiB
# 的报告同样造不出来）：两个二进制由 Makefile 按当前变体建好
# （build/<名>$(MOD_SUFFIX)，见那边的 INSPECT_CTESTS 规则），对象目录与
# -fsanitize 链接参数只在那一处维护，这边只管跑。
ctest_dir="${TA_INSPECT_CTEST_DIR:-$PROJECT_DIR/build}"
run_ctest() { # <二进制名> <用例名> <断言成功时的输出串>
  bin="$ctest_dir/$1${MOD_SUFFIX:-}"
  if [ ! -x "$bin" ]; then
    echo "FAIL - $2 (missing $bin: 先 make test-inspect)" >>"$log"
    return
  fi
  "$bin" >>"$log" 2>&1
  if grep -qF "$3" "$log"; then
    echo "PASS - $2" >>"$log"
  else
    echo "FAIL - $2 (assertions)" >>"$log"
  fi
}
run_ctest walk_dirty_test walk-dirty "walk-dirty ok"
run_ctest oom_report_test oom-report "oom-report ok"
run_ctest alloc_prof_test alloc-prof "alloc-prof ok"
run_ctest prof_dump_test prof-dump "prof-dump ok"
run_ctest proc_meta_test proc-meta-c "proc-meta ok"
run_ctest deadlock_report_test deadlock-report "deadlock-report ok"

# 命名 actor 崩掉时，stderr 的崩溃报告那一行必须点名（driver 的 proc-meta 起了
# 名叫 crashy 的 actor 触发 divzero；子进程 stderr 继承自 driver，落在 $log）。
if grep -qF "(crashy): 'divzero" "$log"; then
  echo "PASS - crash-name" >>"$log"
else
  echo "FAIL - crash-name (crash report line does not name the actor)" >>"$log"
fi

for c in $cases; do
  if ! grep -qF "PASS - $c" "$log"; then
    missing="$missing $c"
  fi
done

reports="$(sanitizer_reports "$log")"

if [ "$status" -eq 0 ] && [ -z "$missing" ] && ! grep -qF "FAIL - " "$log" && [ -z "$reports" ]; then
  # 每个用例一行 PASS（driver 的输出本身就是这个形状，缺一条上面已判失败）。
  grep -F "PASS - " "$log"
  # 条数不写死：加一个用例不必再记着改这里。
  npass="$(grep -cF "PASS - " "$log")"
  echo -e "${GREEN}✅ PASS${NC} (inspect: $npass cases, protocol + lifecycle + metadata + stack + heap + oom.last + trace + prof + compile-reject)"
  PASSED=$((PASSED + 1))
else
  echo -e "${RED}❌ FAIL${NC} (exit $status, missing:${missing:- none}, sanitizer: $([ -n "$reports" ] && echo yes || echo none))"
  print_fail_context "$log"
  # print_fail_context 只看日志末尾，而 driver 跑完后上面又追加了 C 直证的行 ——
  # 真正定位用的 `FAIL - <case> (…)` 行会被挤出去（CI 上只能看到 missing）。把
  # driver 自己的 FAIL 行整行打出来；一条都没有的 missing 就是 driver 没跑完
  # 那条（超时/夹具没起来），这时列出它前后最近完成的用例名。
  if grep -qE "^FAIL - " "$log"; then
    grep -E "^FAIL - " "$log" | cut -c1-1200 | sed 's/^/    ! /'
  fi
  echo "    ? completed: ${driver_pass:-0} PASS, last: $(echo "${driver_last:-}" | cut -c1-60)"
  FAILED=$((FAILED + 1))
  FAILED_TESTS+=("inspect (exit $status, missing:${missing:- none})")
fi

# ===== P3-T7b-audit：§6 覆盖审计补缺的 11 条用例 =====
# 与上面那一趟完全同构（同一份 fixture.tabc、同一组环境变量），只是驱动换成
# test/inspect/scenarios.ta（原来 driver.ta 里没有用例钉住的子句，矩阵见
# .pge/coverage-s6.md），外加一条 C 层直证（名字表不涨，build/scenarios_test*）。
# 用例名一律 s6-<场景号>-<slug>。
slog="$WORK/scenarios.log"
# 预算按变体抬：非 SAN 实测 12s 左右（其中 s6-20 是场景表原文要求的 10 秒压测），
# 但这一趟是「编译 scenarios.ta + 起 10 个 fixture 子进程 + 10 秒压测」，在
# sanitizer 下慢一个量级（TSAN 实跑撞过默认 180s：exit 124）。变体判据只用
# Makefile 导出的事实来源 MOD_SUFFIX（非空 = sanitizer 变体），不另起开关。
if [ -n "${TA_INSPECT_S6_TIMEOUT:-}" ]; then
  s6_timeout="$TA_INSPECT_S6_TIMEOUT"
elif [ -n "${MOD_SUFFIX:-}" ]; then
  s6_timeout=600
else
  s6_timeout=180
fi
run_with_timeout "$s6_timeout" "$PROJECT_DIR/tinyactor" run "$SCRIPT_DIR/inspect/scenarios.ta" >"$slog" 2>&1
s6_status=$?
# 超时也要有可诊断输出：超时落点若在 driver 的编译半程，日志此刻是空的（一条
# 场景行都没有），下面的 print_fail_context 只能打空行。补一行写明预算与预算
# 用尽前已跑完的用例数（PASS/FAIL 行都在日志上文，print 每条都 fflush）。
if [ "$s6_status" -eq 124 ]; then
  s6_ran="$(grep -cE '^(PASS|FAIL) - ' "$slog" 2>/dev/null || true)"
  echo "FAIL - s6-timeout (run_with_timeout ${s6_timeout}s 预算用尽，已跑完 ${s6_ran:-0} 条用例；超时前的用例见日志上文)" >>"$slog"
fi

# 名字表「不涨」的直证（场景 11 末句）：2000 轮起名+死亡后表长回 0、容量不涨。
# 二进制由 Makefile 的 INSPECT_CTESTS 按当前变体建好，这边只管跑。
s6_bin="$ctest_dir/scenarios_test${MOD_SUFFIX:-}"
if [ ! -x "$s6_bin" ]; then
  echo "FAIL - s6-11-name-table (missing $s6_bin: 先 make test-inspect)" >>"$slog"
else
  "$s6_bin" >>"$slog" 2>&1
fi
if grep -qF "names-table ok" "$slog"; then
  echo "PASS - s6-11-name-table" >>"$slog"
else
  echo "FAIL - s6-11-name-table (assertions)" >>"$slog"
fi

s6_cases="s6-2-recv-deadline s6-11-name-table s6-13-usr2-armed s6-15-half-close
          s6-17-long-line s6-17-junk-nonl s6-17-half-eof s6-17-eintr
          s6-18-exit-funnel s6-20-spawn-die s6-29-alloc-sample"
s6_missing=""
for c in $s6_cases; do
  grep -qF "PASS - $c" "$slog" || s6_missing="$s6_missing $c"
done
s6_reports="$(sanitizer_reports "$slog")"
TOTAL=$((TOTAL + 1))

if [ "$s6_status" -eq 0 ] && [ -z "$s6_missing" ] && ! grep -qF "FAIL - " "$slog" && [ -z "$s6_reports" ]; then
  grep -F "PASS - " "$slog"
  # 条数不写死（同上面那一趟）：加一条 s6 用例不必回头改这里。
  s6_npass="$(grep -cF "PASS - " "$slog")"
  echo -e "${GREEN}✅ PASS${NC} (inspect-s6: $s6_npass cases, recv-deadline + usr2-armed + half-close + line-limits + eintr + exit-funnel + spawn-die + alloc-sample + name-table)"
  PASSED=$((PASSED + 1))
else
  echo -e "${RED}❌ FAIL${NC} (inspect-s6 exit $s6_status, missing:${s6_missing:- none}, sanitizer: $([ -n "$s6_reports" ] && echo yes || echo none))"
  print_fail_context "$slog"
  FAILED=$((FAILED + 1))
  FAILED_TESTS+=("inspect-s6 (exit $s6_status, missing:${s6_missing:- none})")
fi

print_summary
[ "$FAILED" -eq 0 ]
