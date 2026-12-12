#!/bin/bash
# test/run_kill_tree_tests.sh — runner 超时整树回收的回归门（issue #623）。
#
# 事故：timeout 的 SIGTERM 只送达链条中间的 bash 包装层，$TAVM 被 reparent
# 成孤儿继续烧核，现场还留 4 个 defunct。这里的被测物不是 TA 程序而是测试
# 基础设施本身——run_with_timeout（lib.sh）——所以不依赖 tinyactor，可在
# 任何 make test 里秒级跑完（实测 ~7s）。
#
# 三个用例，正例 + 事故复现 + 平台语义：
#   1. 快速退出：命令 0 退出、进程组随后为空（不误杀、不误报 124）。
#   2. 事故复现：stub 自身和孙进程都忽略 SIGTERM 且各睡 60s——TERM 阶段
#      打不掉，证明 KILL 升级真的发生；收尾后进程组必须已空、ps 全局无
#      stub 残留。等价于 AC1+AC2 的自动化版。
#   3. 退出码传播：被 14 号信号（SIGALRM，不与 bash/工具常用信号撞车）杀死
#      的命令以 128+14 透出——crash 测试靠这个语义断言退出码。
set -u
cd "$(dirname "$0")/.."
. "$(dirname "$0")/lib.sh"

fail=0
note() { printf '  %-50s ' "$1:"; }
ok()   { echo -e "${GREEN}✅ PASS${NC} ($1)"; }
bad()  { echo -e "${RED}❌ FAIL${NC} ($1)"; fail=$((fail + 1)); }

# group_empty <pgid>：收尾校验（AC3 的独立实现，不复用被测物的判定）
group_empty() {
  local pgid="$1"
  ! kill -0 -- -"$pgid" 2>/dev/null
}

# ---- 1. 快速退出直通 ----
note "quick exit passes through"
run_with_timeout 10 true
rc=$?
pgid=$RUN_TIMEOUT_LAST_PGID
if [ "$rc" -eq 0 ] && group_empty "$pgid"; then
  ok "exit 0, group empty"
else
  bad "rc=$rc group_empty=$(group_empty "$pgid" && echo yes || echo no)"
fi

# ---- 2. 事故复现：TERM 打不掉的整棵树 ----
note "sigterm-ignoring tree is reaped whole"
stub=$(mktemp "${TMPDIR:-/tmp}/kt_stub_XXXXXX.sh")
# trap '' TERM 是信号处置，随 fork/exec 传播给孙进程——两层都打不掉 TERM，
# 只能靠 KILL 升级收掉；这正是 #623 现场（活锁、CPU 200%+）的形态。
cat >"$stub" <<'EOF'
#!/bin/bash
trap '' TERM
sleep 60 &
sleep 60
EOF
t0=$SECONDS
run_with_timeout 2 bash "$stub" >/dev/null 2>&1
rc=$?
elapsed=$((SECONDS - t0))
pgid=$RUN_TIMEOUT_LAST_PGID
# 组号可能被复用，进程名再核一遍才算"无残留"
residue=$(ps -eo pid=,pgid=,command= | awk -v g="$pgid" '$2 == g' | grep -F "$stub" || true)
if [ "$rc" -eq 124 ] && [ "$elapsed" -ge 2 ] && [ "$elapsed" -le 9 ] \
   && group_empty "$pgid" && [ -z "$residue" ]; then
  ok "rc 124 in ${elapsed}s, group -$pgid empty, no residue"
else
  bad "rc=$rc elapsed=${elapsed}s residue=[${residue}]"
fi
rm -f "$stub"

# ---- 3. 信号死亡按 128+sig 透传 ----
note "signal death propagates as 128+sig"
run_with_timeout 10 bash -c 'kill -14 $$'
rc=$?
if [ "$rc" -eq 142 ]; then
  ok "rc 142 (128+SIGALRM)"
else
  bad "rc=$rc (want 142)"
fi

echo "kill-tree regression: 3 cases"
if [ "$fail" -ne 0 ]; then
  echo "KILL-TREE TESTS FAILED: $fail case(s)"
  exit 1
fi
echo "KILL-TREE TESTS PASSED"
