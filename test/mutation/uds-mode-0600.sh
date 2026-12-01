#!/bin/bash
# test/mutation/uds-mode-0600.sh — 把 listen_unix 的 chmod(0600) 变异成 0666，
# 证明 basic/net-unix.ta 的「socket mode is 0600」断言真会红。
#
# 期望：baseline/restored PASS；mode-0666 RED。测试只在 /tmp 副本里改 C 并重建
# net.dylib，工作树不动；清理由 trap 用 find -delete 完成。

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
TARGET="test/basic/net-unix.ta"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/tuds-mode-mut.XXXXXX")"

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

run_case() {
  local label="$1"
  local log="$TMP/$label.log"
  (cd "$TMP" && make lib/net.dylib && ./tinyactor run "$TARGET") >"$log" 2>&1
  local ec=$?
  echo "=== $label (exit=$ec) ==="
  cat "$log"
  if [ "$label" = "baseline" ] || [ "$label" = "restored" ]; then
    grep -qxF "PASS" "$log" || fail "$label 未 PASS"
    if grep -q '^FAIL - ' "$log"; then fail "$label 出现 FAIL 行"; fi
  else
    grep -qxF "FAIL - socket mode is 0600" "$log" ||
      fail "$label 未命中 0600 断言 RED"
    grep -qxF "FAIL" "$log" || fail "$label 末行不是 FAIL"
  fi
}

(cd "$PROJECT_DIR" && tar -cf - --exclude='./build' --exclude='./scratch' .) |
  (cd "$TMP" && tar -xf -) || fail "复制树失败"

cp "$TMP/lib/net.c" "$TMP/lib/net.c.orig"

run_case baseline

python3 - "$TMP/lib/net.c" <<'PY'
import sys
p = sys.argv[1]
s = open(p).read()
old = 'if (chmod(hs->data, 0600) < 0) {'
new = 'if (chmod(hs->data, 0666) < 0) {'
assert s.count(old) == 1, 'chmod 0600 anchor must be unique'
open(p, 'w').write(s.replace(old, new, 1))
PY
[ $? -eq 0 ] || fail "chmod 变异失败"
run_case mode-0666

cp "$TMP/lib/net.c.orig" "$TMP/lib/net.c"
run_case restored

echo "MUTATION-GATE-PASS: baseline/restored=PASS, mode-0666=RED"