#!/bin/bash
# test/run_inspect_tests.sh — P1-T1 inspect 协议骨架门。
#
# 编译 test/inspect/fixture.ta（import "tinyactor:lib/inspect" 的懒 dylib 服务端
# 夹具）成字节码，再让 test/inspect/driver.ta 用 lib/net + lib/json 经真实 UDS
# 走 JSON-RPC 行协议：describe 形状、-32601/-32602/-32603、半包、stop 后 EOF、
# 不调 stop 直接退出的收场钩子、serve 两次 -1、serve(fd)、忙拒 -32000。
# 另跑三条编译期负例（spec L1-4：错类型 / 多余参数必须被 tinyactor build
# 拒绝，输出含 E0001/E0002；欠元数是合法部分应用，不作负例）。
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

log="$WORK/driver.log"
run_with_timeout 60 "$PROJECT_DIR/tinyactor" run "$SCRIPT_DIR/inspect/driver.ta" >"$log" 2>&1
status=$?

cases="describe-shape unknown-method params-error garbage-line half-packet stop-eof exit-without-stop serve-twice serve-fd busy-reject reject-serve-unix-type reject-stop-arg reject-serve-unix-arity"
missing=""
# 编译期负例（spec L1-4）：build 必须失败且诊断含 E0001/E0002。
for pair in bad-serve-unix-type:reject-serve-unix-type \
            bad-stop-arg:reject-stop-arg \
            bad-serve-unix-arity:reject-serve-unix-arity; do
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

for c in $cases; do
  if ! grep -qF "PASS - $c" "$log"; then
    missing="$missing $c"
  fi
done

reports="$(sanitizer_reports "$log")"

if [ "$status" -eq 0 ] && [ -z "$missing" ] && ! grep -qF "FAIL - " "$log" && [ -z "$reports" ]; then
  # 每个用例一行 PASS（driver 的输出本身就是这个形状，缺一条上面已判失败）。
  grep -F "PASS - " "$log"
  echo -e "${GREEN}✅ PASS${NC} (inspect: 13 cases, protocol + lifecycle + compile-reject)"
  PASSED=$((PASSED + 1))
else
  echo -e "${RED}❌ FAIL${NC} (exit $status, missing:${missing:- none}, sanitizer: $([ -n "$reports" ] && echo yes || echo none))"
  print_fail_context "$log"
  FAILED=$((FAILED + 1))
  FAILED_TESTS+=("inspect (exit $status, missing:${missing:- none})")
fi

print_summary
[ "$FAILED" -eq 0 ]