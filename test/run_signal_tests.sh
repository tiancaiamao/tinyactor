#!/bin/bash
# test/run_signal_tests.sh — 信号优雅停机的回归门（issue #624）。
#
# 事故：SIGINT 打进 on_signal 后，handler 里的 atomic_store(&vm->stop,1) 被
# TSAN 插桩拦截去抢运行时全局 SlotLock，而那把锁正被被信号打断的 worker
# 持有 → handler 递归抢锁永不返回，进程烧 479% CPU 挂死 50+ 分钟。修复后
# handler 只写 volatile sig_atomic_t + wake pipe write；置 stop 的决策在
# 正常线程（scheduler.c worker_loop / io_poller_thread 看到 pending 后走
# vm_request_stop 唯一决策点）。
#
# 被测物是宿主的信号路径，三个用例（每种形态各发一次真信号）：
#   1. 长驻程序（main 阻塞在 recv，lib/serve.ta 型）收到 SIGINT：rc=0、
#      程序输出完整、秒级内退出。
#   2. 同一程序收到 SIGTERM：同上。
#   3. 8 个 worker 忙转（TCO 尾递归满转，永不结束）+ main 阻塞在 recv，
#      跑起来之后中途发 SIGINT：必须及时停、不留挂死进程。探针整体放在
#      run_with_timeout（#623）之下——信号打不停进程 → 探针树超时被整组
#      TERM→KILL 收掉，run_with_timeout 返回 124 → FAIL，绝不用裸 timeout。
#
# 失败告警定位三要素：哪个信号、等了几秒（elapsed ms 写文件带出）、
# 进程是否还活着（124 = 超时后仍挂死被收树；kill 失败 = 99，场景无效）。
# 预算 ~6s（每个用例固定 1s 等程序就绪 + 编译 + 秒级收场）。
set -u
cd "$(dirname "$0")/.."
. "$(dirname "$0")/lib.sh"

fail=0
note() { printf '  %-46s ' "$1:"; }
ok()   { echo -e "${GREEN}✅ PASS${NC} ($1)"; }
bad()  { echo -e "${RED}❌ FAIL${NC} ($1)"; fail=$((fail + 1)); }

WORK="$(mktemp -d "${TMPDIR:-/tmp}/sig_XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

TINYACTOR="$PROJECT_DIR/tinyactor"
TAVM="$PROJECT_DIR/tavm"

# 长驻 fixture：打印 READY 后阻塞在 recv，main 永不返回（serve 型）。
cat > "$WORK/idle.ta" <<'EOF'
fn main() {
  print("READY")
  let x = recv()
  print(x)
}
EOF

# 忙转 fixture：8 个 worker 满转（尾递归 TCO，永不返回），main 阻塞在
# recv 挂起 —— VM 只能靠信号收场。
cat > "$WORK/busy.ta" <<'EOF'
fn spin(n : Int) -> Int {
  if n <= 0 {
    spin(1000000)
  } else {
    spin(n - 1)
  }
}

fn worker(main : Pid, k : Int) {
  send(main, spin(k))
}

fn main() {
  print("READY")
  let me = self()
  spawn(fn { worker(me, 1000000000) })
  spawn(fn { worker(me, 1000000001) })
  spawn(fn { worker(me, 1000000002) })
  spawn(fn { worker(me, 1000000003) })
  spawn(fn { worker(me, 1000000004) })
  spawn(fn { worker(me, 1000000005) })
  spawn(fn { worker(me, 1000000006) })
  spawn(fn { worker(me, 1000000007) })
  recv()
}
EOF

for f in idle busy; do
  "$TINYACTOR" build "$WORK/$f.ta" "$WORK/$f.tabc" >/dev/null 2>&1 || {
    echo "SIGNAL TEST FAIL: compile $f.ta" >&2
    exit 1
  }
done

# probe.sh <sig> <tavm> <image> <out> <elapsed-file>
#   起程序 → 确认还活着 → 发信号 → 等退出。rc = 被测进程退出码；
#   99 = 信号发出前进程已死（场景无效，不是通过）。
cat > "$WORK/probe.sh" <<'EOF'
sig=$1; tavm=$2; image=$3; out=$4; elapsed=$5
"$tavm" "$image" > "$out" 2>&1 &
p=$!
sleep 1
kill -0 "$p" 2>/dev/null || exit 99
t0=$(python3 -c 'import time; print(time.time())')
kill "-$sig" "$p" || exit 99
wait "$p"; rc=$?
t1=$(python3 -c 'import time; print(time.time())')
python3 -c "print('%.0f' % ((float('$t1') - float('$t0')) * 1000))" > "$elapsed"
exit "$rc"
EOF

# run_sig <label> <sig> <image>
run_sig() {
  local label=$1 sig=$2 image=$3
  local out="$WORK/$label.out" elapsed="$WORK/$label.ms"
  # 整树超时门（#623）：信号打不停 → 探针 8s 超时被按组收掉 → 124。
  run_with_timeout 8 bash "$WORK/probe.sh" "$sig" "$TAVM" "$image" "$out" "$elapsed"
  local rc=$?
  local ms=$(cat "$elapsed" 2>/dev/null || echo "?")
  if [ "$rc" -eq 124 ]; then
    bad "$label — SIG$sig 后 8s 仍挂死（进程组已被收树）"
    return
  fi
  if [ "$rc" -eq 99 ]; then
    bad "$label — 信号发出前进程已退出，场景无效"
    return
  fi
  if [ "$rc" -ne 0 ]; then
    bad "$label — SIG$sig 停机 rc=$rc（want 0），elapsed=${ms}ms"
    cat "$out" >&2
    return
  fi
  grep -q 'READY' "$out" && ! grep -q 'CRASH' "$out" || {
    bad "$label — 输出不完整（缺 READY 或带 CRASH 报告），elapsed=${ms}ms"
    cat "$out" >&2
    return
  }
  ok "$label — rc=0, ${ms}ms"
}

note "idle SIGINT graceful stop"
run_sig sigint-idle INT "$WORK/idle.tabc"

note "idle SIGTERM graceful stop"
run_sig sigterm-idle TERM "$WORK/idle.tabc"

note "8 busy workers, mid-run SIGINT"
run_sig sigint-busy INT "$WORK/busy.tabc"

if [ "$fail" -gt 0 ]; then
  echo "SIGNAL TESTS: $fail FAILED" >&2
  exit 1
fi
echo "ok signal graceful-stop gate (SIGINT/SIGTERM idle + busy SIGINT)"
