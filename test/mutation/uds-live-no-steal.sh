#!/bin/bash
# test/mutation/uds-live-no-steal.sh — 把 listen_unix 的「活 socket 探测」短路掉，
# 让第二次 listen_unix 无条件 unlink 并抢占路径，证明
# basic/net-unix.ta 的「live socket is not stolen」断言真会红。
#
# 期望：baseline/restored PASS；live-stolen RED。只在 /tmp 副本里改 C 并重建
# net.dylib，工作树不动；清理由 trap 用 find -delete 完成。

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
TARGET="test/basic/net-unix.ta"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/tuds-live-mut.XXXXXX")"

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
    grep -qxF "FAIL - live socket is not stolen" "$log" ||
      fail "$label 未命中活 socket 断言 RED"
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
old = '''        if (rc == 0 || pe == EAGAIN || pe == EWOULDBLOCK || pe == EINPROGRESS) {
            p->last_errno = EADDRINUSE;
            return net_sym(vm, "in_use");
        }
        if (pe != ECONNREFUSED && pe != ENOENT)
            return net_unix_error(vm, p, pe);
'''
new = '''        if (0) {
            p->last_errno = EADDRINUSE;
            return net_sym(vm, "in_use");
        }
        if (0)
            return net_unix_error(vm, p, pe);
'''
assert old in s, 'live-probe anchor missing'
open(p, 'w').write(s.replace(old, new, 1))
PY
[ $? -eq 0 ] || fail "活 socket 变异失败"
run_case live-stolen

cp "$TMP/lib/net.c.orig" "$TMP/lib/net.c"
run_case restored

echo "MUTATION-GATE-PASS: baseline/restored=PASS, live-stolen=RED"