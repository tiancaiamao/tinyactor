#!/bin/bash
# test/lib.sh — Shared test runner functions.
#
# Source this file from a per-category runner script, then call
# run_test / run_category and finish with
# print_summary. All state (counters, paths) is set up here so each
# runner is self-contained.
#
# Each test file is exercised through tinyactor run — the single lisp
# path (lisp backend compile + tavm run) — which verifies the whole
# pipeline produces runnable bytecode. Negative tests (asserting the TA
# compiler rejects the program) since 7b-4 consume driver.ta's shared
# verification chain (parse_module_content + typecheck_report): same
# rejection messages as any other host.

# Colors
GREEN='\033[0;32m'
RED='\033[0;31m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
NC='\033[0m'

# Global counters (reset per category)
PASSED=0
FAILED=0
TOTAL=0
FAILED_TESTS=()

# Project paths
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

# 并发调度（test_jobs / pool_run）：用例彼此独立，run_category 用它把工作
# 摊到 TEST_JOBS 个 worker 上——为什么、怎么记账都写在该文件顶部。
. "$SCRIPT_DIR/pool.sh"

# ---- run_with_timeout：被测命令的整树超时（issue #623）------------------
# 事故链路：timeout -> bash 包装层 -> tinyactor(shell) -> $TAVM。外层 timeout
# 的 SIGTERM 只落在链条中间的 bash 包装层，包装层死后 $TAVM 被 reparent 到
# PID 1，成为孤儿继续烧核。修法不是换信号，而是让被测命令从出生就独占
# 进程组：超时时按**进程组** TERM -> 宽限 -> KILL，收尾后确认组已空——
# 不允许"发了信号就假定成功"。
#
# 进程组由谁创建（按平台二选一，都是"新会话"，顺带免疫 SIGTTIN/TTOU）：
#   - Linux:  setsid（util-linux）
#   - macOS:  /usr/bin/perl 的 POSIX::setsid（macOS 不带 setsid）
# 能力边界：组 kill 只能收回"组成员"。被测进程若自己调 setsid() 建新会话
# 即逃出本组，TERM/KILL 收不到它——此时收尾校验看到组已空，不会有
# WARNING。"不留孤儿"是对本组内进程树的承诺，不是对任意后代的无条件承诺。
# 计时器统一用 bash 轮询：GNU timeout / gtimeout / 纯 bash 三条旧路径收敛成
# 这一份实现——超时语义只有一处，不存在平台漂移。退出码语义与 GNU timeout
# 一致：超时 124，否则命令自身状态（含 128+sig 的信号死亡传播，crash 测试
# 靠这个断言退出码）。

# SIGTERM 之后、SIGKILL 之前的宽限（秒），给忽略 SIGTERM 的进程升级窗口。
# 回归门 test/run_kill_tree_tests.sh 要在 <10s 内证明 KILL 升级，默认值按
# 它的预算校准；要拉长用环境变量，不加配置面。
RUN_TIMEOUT_KILL_GRACE="${RUN_TIMEOUT_KILL_GRACE:-3}"

# _spawn_session_leader cmd...：调用方必须以 `_spawn_session_leader ... &`
# 调用并在后台子壳里 exec——这样 $! 恰好就是 setsid() 之后自任组领袖的那个
# pid，超时路径才能按 -PGID 精确收整棵树。
_spawn_session_leader() {
  if command -v setsid >/dev/null 2>&1; then
    exec setsid "$@"
  fi
  # setsid() 失败（子壳恰为既有组领袖，概率≈0）时 perl 直接退出非零，
  # run_with_timeout 的 wait 会把这个失败亮出来，不会静默退化。
  exec perl -e 'use POSIX qw(setsid); setsid(); exec @ARGV or exit 127' -- "$@"
}

# run_with_timeout <secs> <cmd...>
#   副作用：RUN_TIMEOUT_LAST_PGID 记录本次进程组，供收尾校验/测试断言用。
#   契约：fd8（stdin 保存）/fd9（stderr 保存）是本函数的实现细节，意味着
#   同一 shell 内不得并发调用 run_with_timeout——今天所有入口都满足：
#   pool worker 是独立子进程，fd 天然隔离。
run_with_timeout() {
  local secs=$1; shift
  # 非交互 bash 会把后台 job 的 stdin 接到 /dev/null；fd 0 是管道时
  # （stdin-fd0 / io-fd0 用例）被测进程就会一上来读到 EOF。后台化之前先把
  # fd0 存到高位 fd，再把这份重定向给被测进程（9 已被上面的 stderr 保存
  # 占用，stdin 用 8）。子进程持有自己的 dup，spawn 完立刻关掉 8。
  exec 8<&0
  _spawn_session_leader "$@" <&8 &
  local pgid=$!
  exec 8<&-
  RUN_TIMEOUT_LAST_PGID=$pgid

  # 轮询期间压掉 bash 的后台 job 死亡通告（"... Segmentation fault: 11 ..."）：
  # crash 测试里的信号死亡是**预期**行为，通告只会污染 runner 输出。fd2 先
  # 存到 9，轮询一结束就换回——TERM/KILL 与下面的 WARNING 都走原始 stderr，
  # 真正的错误不吞。（通告是 bash 在轮询途中异步收割 job 时打的，光给
  # wait 加 2>/dev/null 压不住。）
  exec 9>&2 2>/dev/null
  # 计时轮询 0.1s 粒度，且 sleep 放在"先查活"之后：快速用例（毫秒级结束）
  # 直接穿过循环，不吃固定开销；预算误差也就一个间隔量级，不会取整到 1s
  local max_ticks=$((secs * 10))
  local ticks=0
  while kill -0 "$pgid" 2>/dev/null && [ "$ticks" -lt "$max_ticks" ]; do
    sleep 0.1
    ticks=$((ticks + 1))
  done
  exec 2>&9 9>&-

  if [ "$ticks" -lt "$max_ticks" ]; then
    # 命令自己退了（含信号死亡）：状态码透传，128+sig 语义与 GNU timeout 一致
    wait "$pgid" 2>/dev/null
    return $?
  fi

  # 超时：按组 TERM -> 宽限 -> 组内仍活着的（忽略 SIGTERM 的）升级 KILL
  kill -TERM -- -"$pgid" 2>/dev/null
  local grace=0
  while [ "$grace" -lt "$RUN_TIMEOUT_KILL_GRACE" ] && kill -0 -- -"$pgid" 2>/dev/null; do
    sleep 1
    grace=$((grace + 1))
  done
  kill -KILL -- -"$pgid" 2>/dev/null
  wait "$pgid" 2>/dev/null
  # 收尾校验（AC3）：组必须已空。先睡 1s 等刚被 KILL 的孙进程被 init
  # 收割——defunct 残留正是事故现场的另一半。ps 按 PGID 过滤只能用
  # -eo（Linux 的 ps -g 选的是 GID 不是 PGID）。
  sleep 1
  if kill -0 -- -"$pgid" 2>/dev/null; then
    echo "run_with_timeout: WARNING: process group -$pgid still alive after SIGKILL:" >&2
    ps -eo pid=,pgid=,command= | awk -v g="$pgid" '$2 == g' | sed 's/^/    /' >&2
  fi
  return 124
}

TINYACTOR="$PROJECT_DIR/tinyactor"

# Per-attempt wall-clock budget (seconds) for a single test. Most tests finish
# well within this; the ~5.5k-line typecheck-driven ones take ~13s locally and
# ~3x longer on slow CI runners, so 60s keeps them green without false
# timeouts. A runner may raise it for phases that are inherently slower (e.g.
# the GC stress round collects on every allocation — see run_gc_tests.sh).
TEST_TIMEOUT="${TEST_TIMEOUT:-60}"

# Skip list: tests known to be flaky (bash word-list matched per basename)
SKIP_LIST="echo_test.ta"

# is_skipped: return 0 if the given basename is in the skip list
is_skipped() {
  local base="$1"
  case " $SKIP_LIST " in
    *" $base "*) return 0 ;;
    *) return 1 ;;
  esac
}

# Negative tests (files named *-errors.ta / *-parse-errors.ta /
# *-module-errors.ta) assert that the compiler REJECTS the file: exit != 0 plus
# a message proving it was rejected for the intended reason. The suffix picks
# the contract and the table below is its single definition — run_test judges
# every kind with the same steps (rejected? then does the `// expect:` message
# match?), so adding a kind is adding a row.
#
# `;`-separated columns, no field may contain `;`:
#   suffix      basename glob; narrower kinds first, since *-errors.ta also
#               matches *-parse-errors.ta / *-module-errors.ta
#   accept-on   carrier of the "was it rejected?" ERE: log = whole log,
#               line = first line only
#   accept-RE   ERE searched in that carrier (exit != 0 is always required too)
#   expect-on   carrier of the `// expect:` fixed-string match: log | line
#   pass        verdict text when the rejection is as expected
#   fail        verdict text when the rejection is missing or its message off
#   fail-entry  FAILED_TESTS tail when the rejection is missing altogether
#
# The carriers are deliberately not uniform:
#   - module-errors reads the whole log: since 7b-4 the rejection comes from
#     driver.ta's import resolution, where the named messages "module not
#     found" / "invalid module name" (docs/modules.md E2: empty segment, ".."
#     segment, dotless identity) only appear on that path, while a crash dump
#     like "error: cdr: ..." would also satisfy a bare "error:" and mask the
#     bug (issue #105).
#   - parse-errors reads only line 1: that is where the driver reports a parse
#     error, so anything further down is somebody else's output and must not
#     count as this test having been rejected.
#   - errors accepts on line 1 ("type error" / "parse error") but matches
#     `// expect:` against the whole log — the typecheck header is line 1 and
#     the [E00xx] detail lines follow it (e.g. E0005, issue #118).
NEGATIVE_KINDS='
*-module-errors.ta;log;module not found|invalid module name;log;rejected at import resolution;expected import-resolution rejection;expected module-not-found rejection
*-parse-errors.ta;line;error:;line;rejected with error message;expected error rejection;expected error rejection
# scope-errors (hygiene etc.) must sit above *-errors.ta: its rejections are
# driver/module-level (line 1 has no "type error" header), and the broader
# glob would otherwise claim the file first.
*-scope-errors.ta;line;error:;line;rejected by compiler;expected compiler rejection;expected compiler rejection
*-errors.ta;line;type error|parse error;log;rejected by compiler;expected compiler rejection;expected compiler rejection
'

# negative_row <basename> -> print the NEGATIVE_KINDS row for that file
# (empty output = not a negative test)
negative_row() {
  local base="$1" row suffix
  while read -r row; do
    case "$row" in ''|'#'*) continue ;; esac   # table padding / comment
    suffix="${row%%;*}"
    # suffix is a glob on purpose (*-errors.ta); quoting it would make every
    # negative test fall through to the positive branches.
    # shellcheck disable=SC2254
    case "$base" in $suffix) printf '%s\n' "$row"; return ;; esac
  done <<< "$NEGATIVE_KINDS"
}

# expected_pattern file -> print the first `// expect: <pattern>` line's
# pattern (fixed string, grep -F). Empty output = no expectation. Negative
# tests can use this to assert on the error message itself (e.g. the
# reported line number, issue #91) instead of only "was rejected".
expected_pattern() {
  local file="$1"
  grep -m1 '^// expect: ' "$file" 2>/dev/null | sed 's/^\/\/ expect: //'
}

# log_read FILE — FILE with NUL bytes stripped.
#
# 程序输出可以带 NUL（TA 字符串是 char* + len，见 test/basic/string-escapes.ta），
# 而 bash 变量是 C 字符串，装不下 NUL：4.3+ 每遇到一次就往 stderr 打一行
# "warning: command substitution: ignored null byte in input"（#643）。噪声本身
# 无害，但它常年挂在 gate 日志里，真出现「输出带 NUL」的回归时反而被忽略。
# 所以凡是把**日志读进 shell 变量**的 $(...) 都走这里——字节仍原样留在 log
# 文件里，被测程序的 NUL 语义不受影响，剥掉的只是 shell 的副本。
log_read() {
  LC_ALL=C tr -d '\000' < "$1"
}

# sanitizer_reports LOG -> print sanitizer report blocks (TSAN / ASAN /
# UBSAN) verbatim, each capped in aggregate by SANITIZER_REPORT_MAX_LINES.
# A block runs from its header (a `WARNING:|ERROR: <X>Sanitizer:` line or a
# UBSAN `: runtime error:` line — both pid-prefixed forms tolerated) through
# its `SUMMARY: <X>Sanitizer:` line, with one leading `====` separator kept
# for visual framing. A report is ~40 lines before the two racing stacks'
# #0/#1 frames appear, so printing it whole is what makes a red sanitizer
# gate diagnosable (tail -10 cuts exactly those frames); the cap keeps a
# log peppered with dozens of reports from flooding CI output.
SANITIZER_REPORT_MAX_LINES="${SANITIZER_REPORT_MAX_LINES:-200}"
sanitizer_reports() {
  log_read "$1" | awk -v max_lines="$SANITIZER_REPORT_MAX_LINES" '
    { line[NR] = $0 }
    start == 0 && (/WARNING: [A-Za-z]*Sanitizer: / || /ERROR: [A-Za-z]*Sanitizer: / ||
                   /: runtime error: /) { start = NR }
    /^SUMMARY: [A-Za-z]*Sanitizer:/ {
      s = (start > 0) ? start : NR
      start = 0
      if (s > 1 && line[s-1] ~ /^={5,}$/) s--
      for (i = s; i <= NR && printed < max_lines; i++) {
        print line[i]
        printed++
      }
    }
  '
}

# print_fail_context LOG — the failure-scene printer shared by every
# positive-test FAIL branch: sanitizer reports are extracted whole (see
# sanitizer_reports), everything else keeps the short readable tail.
print_fail_context() {
  local reports
  reports=$(sanitizer_reports "$1")
  if [ -n "$reports" ]; then
    echo "$reports" | sed 's/^/    | /'
  else
    sed 's/^/    | /' "$1" | tail -10
  fi
}

# run_test: run a single .ta file via tinyactor run
run_test() {
  local file="$1"
  local base=$(basename "$file")
  local env_prefix="${2:-}"
  # Negative tests (errors/parse-errors/module-errors) since 7b-4 rely on
  # driver.ta's shared verification chain — same rejection messages.
  local log=$(mktemp "${TMPDIR:-/tmp}/tr_${base%.ta}_$$XXXXXX.log")

  TOTAL=$((TOTAL + 1))
  printf "  %-50s " "$base:"

  # Skip known-flaky network tests
  if is_skipped "$base"; then
    echo -e "${YELLOW}⏭  SKIP${NC} (flaky: port contention)"
    rm -f "$log"
    return
  fi

          # Retry on timeout for flaky network tests

  local max_attempts=3
    local exit_code=0
  local run_status=0
  local start=$SECONDS

  # Per-attempt budget is the runner-wide TEST_TIMEOUT, so a runner can widen
  # it for an inherently slower phase without touching this loop. The loop
  # still retries on 124, so a genuine hang costs max_attempts × TEST_TIMEOUT.
  local timeout_secs="$TEST_TIMEOUT"
  for ((attempt=1; attempt<=max_attempts; attempt++)); do
    run_with_timeout "$timeout_secs" bash -c "cd '$PROJECT_DIR' && $env_prefix '$TINYACTOR' run '$file'" >"$log" 2>&1
    run_status=$?
    exit_code=$run_status
    # Retry timeouts (124) always. Also retry SIGABRT (134) for GC stress
    # tests: they are timing-sensitive and occasionally trip GC assertions
    # on slow CI runners, but pass reliably locally — a persistent failure
    # still surfaces after the final attempt.
    if [ $exit_code -ne 124 ] && { [ $exit_code -ne 134 ] || [[ "$file" != *"/gc/"* ]]; }; then
      break
    fi
  done

  local elapsed=$((SECONDS - start))
  local output=$(log_read "$log" | head -1)
  # 失败现场留痕：负例 FAIL 分支都拼上 log 头几行，CI 上才有得查
  local log_head=$(log_read "$log" | head -6 | tr '\n' '|' | cut -c1-500)

  # Output assertions for positive tests: `// expect: <pattern>` requires
  # the pattern to appear in the output (compiler warnings included);
  # `// expect-not: <pattern>` requires it to be absent. Fixed-string match.
  local expect_pat=""
  expect_pat=$(expected_pattern "$file")
  local expect_not=""
  expect_not=$(grep -m1 '^// expect-not: ' "$file" 2>/dev/null | sed 's/^\/\/ expect-not: //')

  # Negative test? Its NEGATIVE_KINDS row says what a rejection has to look
  # like here (which carrier each grep reads, and the verdict wording); the
  # judgment itself is the same for every kind.
  local neg_row=""
  neg_row=$(negative_row "$base")
  if [ -n "$neg_row" ]; then
    # column 1 (the suffix) is consumed by negative_row
    local accept_on accept_re expect_on pass_msg fail_msg fail_entry
    IFS=';' read -r _ accept_on accept_re expect_on pass_msg fail_msg fail_entry <<< "$neg_row"
    local accept_text="$output" expect_text="$output"
    if [ "$accept_on" = log ]; then accept_text=$(log_read "$log"); fi
    if [ "$expect_on" = log ]; then expect_text=$(log_read "$log"); fi
    if [ $exit_code -ne 0 ] && grep -qE "$accept_re" <<< "$accept_text"; then
      if [ -n "$expect_pat" ] && ! grep -qF "$expect_pat" <<< "$expect_text"; then
        echo -e "${RED}❌ FAIL${NC} (rejected but output missing: $expect_pat) (${elapsed}s)"
        FAILED=$((FAILED + 1))
        FAILED_TESTS+=("run $base (missing expected: $expect_pat)")
      else
        echo -e "${GREEN}✅ PASS${NC} ($pass_msg) (${elapsed}s)"
        PASSED=$((PASSED + 1))
      fi
    else
      echo -e "${RED}❌ FAIL${NC} ($fail_msg; log: $log_head) (${elapsed}s)"
      FAILED=$((FAILED + 1))
      FAILED_TESTS+=("run $base ($fail_entry)")
    fi
    rm -f "$log"
    return
  fi

  if [ $exit_code -eq 139 ]; then
    echo -e "${RED}❌ FAIL${NC} (SEGFAULT) (${elapsed}s)"
    FAILED=$((FAILED + 1))
    FAILED_TESTS+=("run $base (SEGFAULT)")
    elif [ $exit_code -eq 124 ]; then
    echo -e "${RED}❌ FAIL${NC} (TIMEOUT) (${elapsed}s)"
    # 超时现场：被杀前捕获的 stdout/stderr 留痕（stderr 含 run_tavm 的
    # rebuild 标记与 driver 阶段标记），否则 CI 挂死无法定位卡在哪个阶段
    if [ -n "$output" ]; then
      echo "$output" | tail -8 | sed 's/^/    | /'
    fi
    FAILED=$((FAILED + 1))
    FAILED_TESTS+=("run $base (TIMEOUT)")
    elif [ $exit_code -ne 0 ]; then
    echo -e "${RED}❌ FAIL${NC} (exit $exit_code) (${elapsed}s)"
    # 失败现场：正例 exit!=0 时把捕获的输出留痕，CI 上才有得查
    print_fail_context "$log"
    FAILED=$((FAILED + 1))
    FAILED_TESTS+=("run $base")
  elif [ -z "$output" ]; then
    echo -e "${RED}❌ FAIL${NC} (NO OUTPUT) (${elapsed}s)"
    FAILED=$((FAILED + 1))
    FAILED_TESTS+=("run $base (NO OUTPUT)")
  else
    local fail=""
    if [ -n "$expect_pat" ] && ! grep -qF "$expect_pat" "$log"; then
      fail="missing expected: $expect_pat"
    fi
    if [ -z "$fail" ] && [ -n "$expect_not" ] && grep -qF "$expect_not" "$log"; then
      fail="unexpected output: $expect_not"
    fi
    if [ -n "$fail" ]; then
      echo -e "${RED}❌ FAIL${NC} ($fail) (${elapsed}s)"
      # 失败现场：期望输出缺失时同样留痕（CI 上才有得查）
      print_fail_context "$log"
      FAILED=$((FAILED + 1))
      FAILED_TESTS+=("run $base ($fail)")
    else
      echo -e "${GREEN}✅ PASS${NC} - \"$output\" (${elapsed}s)"
      PASSED=$((PASSED + 1))
    fi
  fi
  rm -f "$log"
}


# run_category: run all .ta files in a directory
#
# 用例之间没有依赖（各自一个 tinyactor run 进程），所以摊到 TEST_JOBS 个
# worker 上并发跑：每个 worker 的 stdout 落到自己的顺序文件，汇总时按文件名
# 顺序重放——看到的输出时序与串行一致，判定仍由 run_test 打的那一行 ✅/❌
# 折算。TEST_JOBS=1 即原来的串行行为（同一份代码，只是 1 个 worker）。
run_category() {
  local cat_name="$1"
  local cat_dir="$2"
  echo -e "${BLUE}[${cat_name}]${NC}"
  local -a files=()
  local f
  for f in "$cat_dir"/*.ta; do
    [ -f "$f" ] || continue
    files+=("$f")
  done
  if [ ${#files[@]} -eq 0 ]; then
    echo ""
    return
  fi

  local jobs out i verdict
  jobs=$(test_jobs)
  out=$(mktemp -d "${TMPDIR:-/tmp}/cat_XXXXXX")
  pool_run "$jobs" "$out" run_test "${files[@]}"

  for i in "${!files[@]}"; do
    verdict=$(log_read "$out/$i.log")
    printf '%s\n' "$verdict"
    TOTAL=$((TOTAL + 1))
    case "$verdict" in
      *"✅ PASS"*) PASSED=$((PASSED + 1)) ;;
      *"❌ FAIL"*)
        FAILED=$((FAILED + 1))
        # 判定细节（missing expected / TIMEOUT …）就在上面重放的那一行里，
        # 汇总只留用例名，不重复照抄。
        FAILED_TESTS+=("run $(basename "${files[$i]}")")
        ;;
    esac
  done
  rm -rf "$out"
  echo ""
}

# print_summary: print test results
print_summary() {
  echo -e "${BLUE}=========================================${NC}"
  echo -e "${BLUE}Test Summary${NC}"
  echo -e "${BLUE}=========================================${NC}"
  echo "Total:   $TOTAL"
  echo -e "Passed:  ${GREEN}$PASSED${NC}"
  if [ $FAILED -gt 0 ]; then
    echo -e "Failed:  ${RED}$FAILED${NC}"
  else
    echo "Failed:  $FAILED"
  fi
  echo ""
    if [ ${#FAILED_TESTS[@]} -gt 0 ]; then
    echo -e "${YELLOW}Failed tests:${NC}"
    for t in "${FAILED_TESTS[@]}"; do
      echo -e "  ${RED}❌${NC} $t"
    done
    echo ""
  fi
}
