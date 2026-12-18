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
# 负例部分（spec L1-4）：错类型 / 多余参数必须被 tinyactor build 拒绝，输出含
# E0001/E0002；欠元数是合法部分应用，不作负例。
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
# 实测本机整趟 4.6s、树外 TSAN 副本 driver 49s（整脚本 79s）。默认 360s 是按
# TSAN × 机器忙时留的余量（被别的构建压住时 TSAN 真的会摸到 180s），本机紧时
# 用 TA_INSPECT_TIMEOUT 抬。
run_with_timeout "${TA_INSPECT_TIMEOUT:-360}" "$PROJECT_DIR/tinyactor" run "$SCRIPT_DIR/inspect/driver.ta" >"$log" 2>&1
status=$?

cases="describe-shape unknown-method params-error garbage-line half-packet stop-eof
       exit-without-stop serve-twice serve-fd busy-reject proc-meta proc-paging
       proc-prims proc-stuck proc-stack vm-dump stack-dead stack-churn
       heap-objects heap-trunc heap-stats heap-prims
       oom-none oom-last oom-stopping oom-prims trace-rpc
       reject-serve-unix-type reject-stop-arg reject-serve-unix-arity
       reject-inspect-name-type reject-inspect-procs-type
       reject-inspect-proc-info-type reject-inspect-name-arity
       reject-inspect-proc-stack-type reject-inspect-heap-objects-type
       reject-inspect-heap-objects-top-type walk-dirty crash-name oom-report"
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

# heap_walk_hist 遇脏堆 / 撞预算的直证（场景 21/24 的 truncated 出口）：
# 「arena 里只有半个对象」在 TA 侧造不出来，只能在 C 层摆。
# 直接链 VM 的对象（main.o 除外）；对象目录与链接参数跟着当前树的变体走
# —— ASAN/TSAN/COV 各有一份自己的运行时，认目录名，不另抄一份编译配置。
walk_obj_dir=""
walk_ldflags="-lpthread -ldl -lm"
for d in "$PROJECT_DIR/obj_tsan" "$PROJECT_DIR/obj_asan" "$PROJECT_DIR/obj_cov" \
         "$PROJECT_DIR/src"; do
  [ -f "$d/gc.o" ] || continue
  walk_obj_dir="$d"
  case "$d" in
    */obj_tsan) walk_ldflags="-fsanitize=thread $walk_ldflags" ;;
    */obj_asan) walk_ldflags="-fsanitize=address $walk_ldflags" ;;
    */obj_cov) walk_ldflags="-fprofile-instr-generate $walk_ldflags" ;;
  esac
  break
done
if [ -n "$walk_obj_dir" ] && cc -Wall -Wextra -std=c99 -O2 -I"$PROJECT_DIR" \
    -o "$WORK/walk_dirty_test" "$SCRIPT_DIR/inspect/walk_dirty_test.c" \
    $(ls "$walk_obj_dir"/*.o | grep -v '/main\.o$') $walk_ldflags \
    >"$WORK/walk-build.log" 2>&1; then
    "$WORK/walk_dirty_test" >>"$log" 2>&1
  if grep -qF "walk-dirty ok" "$log"; then
    echo "PASS - walk-dirty" >>"$log"
  else
    echo "FAIL - walk-dirty (assertions)" >>"$log"
  fi
else
  echo "FAIL - walk-dirty (build: $(tail -3 "$WORK/walk-build.log" | tr '\n' ' '))" >>"$log"
fi

# 命名 actor 崩掉时，stderr 的崩溃报告那一行必须点名（driver 的 proc-meta 起了
# 名叫 crashy 的 actor 触发 divzero；子进程 stderr 继承自 driver，落在 $log）。
if grep -qF "(crashy): 'divzero" "$log"; then
  echo "PASS - crash-name" >>"$log"
else
  echo "FAIL - crash-name (crash report line does not name the actor)" >>"$log"
fi

# 'oom 报告缓冲按整行截断的直证（> 8 KiB 的报告在 TA 侧造不出来：真写进缓冲的
# 两段文本最坏也只有 5.3 KiB 左右）—— 同一个对象目录、同一套链接参数。
if [ -n "$walk_obj_dir" ] && cc -Wall -Wextra -std=c99 -O2 -I"$PROJECT_DIR" \
    -o "$WORK/oom_report_test" "$SCRIPT_DIR/inspect/oom_report_test.c" \
    $(ls "$walk_obj_dir"/*.o | grep -v '/main\.o$') $walk_ldflags \
    >"$WORK/oom-build.log" 2>&1; then
  "$WORK/oom_report_test" >>"$log" 2>&1
  if grep -qF "oom-report ok" "$log"; then
    echo "PASS - oom-report" >>"$log"
  else
    echo "FAIL - oom-report (assertions)" >>"$log"
  fi
else
  echo "FAIL - oom-report (build: $(tail -3 "$WORK/oom-build.log" | tr '\n' ' '))" >>"$log"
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
  echo -e "${GREEN}✅ PASS${NC} (inspect: 39 cases, protocol + lifecycle + metadata + stack + heap + oom.last + trace + compile-reject)"
  PASSED=$((PASSED + 1))
else
  echo -e "${RED}❌ FAIL${NC} (exit $status, missing:${missing:- none}, sanitizer: $([ -n "$reports" ] && echo yes || echo none))"
  print_fail_context "$log"
  FAILED=$((FAILED + 1))
  FAILED_TESTS+=("inspect (exit $status, missing:${missing:- none})")
fi

print_summary
[ "$FAILED" -eq 0 ]