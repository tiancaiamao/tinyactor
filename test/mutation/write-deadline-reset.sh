#!/bin/bash
# test/mutation/write-deadline-reset.sh — 把 tcp.write_deadline 的绝对 deadline
# 变异成「每次 partial write 重置」并重跑 tcp-write-timeout.ta。
#
# 期望：原始 / 恢复后 PASS；reset（以及 reset + 删掉 TA 守卫）必须 RED。
# 测试在复制树里跑，绝不修改工作树；清理由 trap 用 find -delete 完成。

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
TARGET="test/basic/tcp-write-timeout.ta"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/b23-wdmut.XXXXXX")"

cleanup() {
  if [ -n "${TMP:-}" ] && [ -d "$TMP" ]; then
    find "$TMP" -depth -delete 2>/dev/null || true
  fi
}
trap cleanup EXIT

fail() {
  echo "MUTATION-GATE-FAIL: $*" >&2
  exit 1
}

# 在复制树里跑目标测试；日志留到清理前，便于失败时打印。
run_case() {
  local label="$1"
  local log="$TMP/$label.log"
  (cd "$TMP" && ./tinyactor run "$TARGET") >"$log" 2>&1
  local ec=$?
  echo "=== $label (exit=$ec) ==="
  cat "$log"
  if [ "$label" = "baseline" ] || [ "$label" = "restored" ] || [ "$label" = "restored-2" ]; then
    grep -qxF "PASS" "$log" || fail "$label 未 PASS"
    if grep -q '^FAIL - ' "$log"; then fail "$label 出现 FAIL 行"; fi
  else
    grep -qxF "FAIL - deadline is absolute across partial writes" "$log" ||
      fail "$label 未命中目标断言 RED"
    grep -qxF "FAIL" "$log" || fail "$label 末行不是 FAIL"
  fi
}

# 复制树（排除大体积构建产物与 scratch），保留 vendor 符号链接。
(cd "$PROJECT_DIR" && tar -cf - --exclude='./build' --exclude='./scratch' .) |
  (cd "$TMP" && tar -xf -) || fail "复制树失败"

cp "$TMP/lib/tcp.ta" "$TMP/lib/tcp.ta.orig"

run_case baseline

# 变异 1：递归时把剩余 deadline 换成重新计满的原始预算。
python3 - "$TMP/lib/tcp.ta" <<'PY'
import sys
p = sys.argv[1]
s = open(p).read()
old = 'write_deadline(fd, str.substr(s, n, str.length(s) - n), total + n, deadline)'
new = 'write_deadline(fd, str.substr(s, n, str.length(s) - n), total + n, time.monotonic_ms() + 200)'
assert old in s, 'reset mutation anchor missing'
open(p, 'w').write(s.replace(old, new, 1))
PY
[ $? -eq 0 ] || fail "reset 变异失败"
run_case reset

cp "$TMP/lib/tcp.ta.orig" "$TMP/lib/tcp.ta"
run_case restored

# 变异 2：reset + 同时删掉 TA 层的绝对守卫（与验收发现一致）。
python3 - "$TMP/lib/tcp.ta" <<'PY'
import sys
p = sys.argv[1]
s = open(p).read()
old = 'write_deadline(fd, str.substr(s, n, str.length(s) - n), total + n, deadline)'
new = 'write_deadline(fd, str.substr(s, n, str.length(s) - n), total + n, time.monotonic_ms() + 200)'
assert old in s, 'reset mutation anchor missing'
s = s.replace(old, new, 1)
old_guard = '  if now >= deadline {'
new_guard = '  if 0 == 1 {'
assert old_guard in s, 'guard mutation anchor missing'
open(p, 'w').write(s.replace(old_guard, new_guard, 1))
PY
[ $? -eq 0 ] || fail "reset+no-guard 变异失败"
run_case reset-no-guard

cp "$TMP/lib/tcp.ta.orig" "$TMP/lib/tcp.ta"
run_case restored-2

echo "MUTATION-GATE-PASS: baseline/restored=PASS, reset/reset-no-guard=RED"