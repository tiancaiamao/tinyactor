#!/bin/bash
# test/run_inspect_client_tests.sh — P3-T6 `tinyactor attach` 客户端门。
#
# 夹具照 test/run_inspect_tests.sh：test/inspect/fixture.ta 编成字节码，各模式
# 起一个真服务端进程（stdin 挂 FIFO 保持活着，命令从同一个 FIFO 喂）。
# 被测对象只经 CLI：`tinyactor attach`（REPL / --json / 一次性命令三种形态，
# 以及 .tabc 镜像那条路本身）。
#
# 覆盖：
#   - `--json`：一行一问一答（REPL 式喂 JSON、一次性给方法名）；
#   - 一次性命令：`ps` / `where` / `dump --limit` / `mem` / `mem PID --diff` /
#     `oom`（没 'oom 过 + 有报告两条）/ `vm` / `events` 三态 / 原始方法
#     `proc.info --pid`；坏参数本地报错（rc=2，stderr 含 usage）、服务端拒绝
#     rc=1、不存在的 pid；
#   - REPL：抬头、`where` 的 exact:false 醒目、`dump` 的 truncated 醒目、
#     未知方法的服务端拒绝不打断循环、`?`、`quit`、EOF 报「进程已退出」；
#   - `flame`：自己开的（prof.start → 等武装 → 等够秒 → prof.dump → 自己
#     prof.stop）、`--profile` 已经在采的进程（只 dump 不 stop，cpu_armed 仍
#     为 true）、`flame alloc` 对 `--profile` 进程回那句人话 + 非 0；
#   - 场景 7：1 worker + 池子被 flock 冻住时 `vm` / `ps` / `where` 的墙钟耗时
#     （记数字，不设硬门：CI 机器忙时 100 ms 不是稳定承诺）；
#   - 假服务端（同目录现编的 TA 小程序，不用 python/socat）：describe 回
#     protocol 2 → 客户端必须拒绝并退出非 0。
#
# 脚本不写死 dylib 名：tavm 按编译期的 MOD_SUFFIX 懒装载对应变体。
set -u

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
# shellcheck source=test/lib.sh
. "$SCRIPT_DIR/lib.sh"

WORK="$(mktemp -d "${TMPDIR:-/tmp}/inspect_client_XXXXXX")"
LOG="$WORK/cases.log"
: >"$LOG"
SPAWNED=""

cleanup() {
  local p
  for p in $SPAWNED; do disown "$p" 2>/dev/null; kill -9 "$p" 2>/dev/null; done
  rm -f "$PROJECT_DIR/build/inspect_client_fake_server.ta"
  rm -rf "$WORK"
}
trap cleanup EXIT

TAVM="${TA_INSPECT_CLIENT_TAVM:-$PROJECT_DIR/tavm}"
FIXTURE="$WORK/fixture.tabc"

TOTAL=1

if ! "$PROJECT_DIR/tinyactor" build "$SCRIPT_DIR/inspect/fixture.ta" "$FIXTURE" \
    >"$WORK/fixture-build.log" 2>&1; then
  echo -e "${RED}❌ FAIL${NC} (fixture build failed)"
  sed 's/^/    | /' "$WORK/fixture-build.log" | tail -12
  FAILED=$((FAILED + 1))
  FAILED_TESTS+=("inspect-client (fixture build)")
  print_summary
  exit 1
fi

# 假服务端（protocol != 1）：TA 小程序，和别的夹具一样现编 —— 不为一个负例
# 引入 python/socat 这种外部依赖。源码得落在仓库树的 build/（gitignored）里：
# import 解析的根是从**入口源文件**向上找 vendor/，$WORK 在 /var/folders 下
# 够不着它。
FAKE_SRC="$PROJECT_DIR/build/inspect_client_fake_server.ta"
mkdir -p "$PROJECT_DIR/build"
cat >"$FAKE_SRC" <<'EOF'
import "tinyactor:lib/list"
import "tinyactor:lib/net"
import "tinyactor:lib/os"
import "tinyactor:lib/str"
import "tinyactor:lib/time"

// 假服务端：accept 一个连接，读一行（客户端发的 describe），回 protocol 2，
// 停一下再关。只服务一个连接，自己退出。
fn read_head(fd, acc) {
  match net.read(fd, 1024) {
    s when string?(s) ->
      if str.index_of(acc <> s, "\n") >= 0 { acc <> s } else { read_head(fd, acc <> s) }
    'eof -> acc
    -1 -> acc
    _ -> read_head(fd, acc)
  }
}

fn serve(lfd) {
  print("READY")
  match net.accept(lfd) {
    c when int?(c) && c >= 0 -> {
      let _ = read_head(c, "")
      let _ = net.write(c, "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"protocol\":2,\"runtime\":\"tinyactor\",\"version\":\"fake\",\"pid\":1,\"workers\":1,\"commands\":[]}}\n")
      let _ = time.sleep(300)
      let _ = net.close(c)
      0
    }
    _ -> serve(lfd)
  }
}

fn main() {
  let args = os.args()
  let sock = match list.nth(args, 1) {
    s when string?(s) -> s
    _ -> ""
  }
  match net.listen_unix(sock) {
    lfd when int?(lfd) && lfd >= 0 -> serve(lfd)
    _ -> {
      print("FAKE-BIND-FAIL")
      1
    }
  }
}
EOF
if ! "$PROJECT_DIR/tinyactor" build "$FAKE_SRC" "$WORK/fake_server.tabc" \
    >"$WORK/fake-build.log" 2>&1; then
  echo -e "${RED}❌ FAIL${NC} (fake server build failed)"
  sed 's/^/    | /' "$WORK/fake-build.log" | tail -12
  FAILED=$((FAILED + 1))
  FAILED_TESTS+=("inspect-client (fake server build)")
  print_summary
  exit 1
fi

# 客户端镜像先备好：`attach` 自己也会建（ensure_inspect_client_image），但那是
# 第一次调用的 2s 编译 —— 场景 7 的计时不该把它算进去。
CLIENT_IMG="$PROJECT_DIR/tools/inspect_client.tabc"
if [ ! -s "$CLIENT_IMG" ]; then
  "$PROJECT_DIR/tinyactor" build "$PROJECT_DIR/tools/inspect_client.ta" "$CLIENT_IMG" \
    >"$WORK/client-image.log" 2>&1
fi

# ---------------------------------------------------------------- 夹具管理

# start_fixture <名字> <socket> <命令...>
#   stdin 挂在一个「永不出声」的 FIFO 上：fixture 的 command_loop 一读到 EOF
#   就返回，main 随即死、服务线程跟着收场 —— 所以写端由 sleep 一直开着，要
#   喂命令（prof 模式的 spin / alloc）就 send_cmd 往同一个 FIFO 里写。
start_fixture() {
  local name="$1" sock="$2"; shift 2
  local fifo="$WORK/$name.fifo"
  mkfifo "$fifo"
  sleep 600 >"$fifo" &
  SPAWNED="$SPAWNED $!"
  "$@" <"$fifo" >"$WORK/$name.log" 2>&1 &
  local pid=$!
  SPAWNED="$SPAWNED $pid"
  # 按名字记 pid（eof 用例要中途杀掉对端）：bash 3.2 没有关联数组，用 eval。
  eval "FIXPID_$name=$pid"
  local i=0
  while [ "$i" -lt 400 ]; do
    [ -S "$sock" ] && grep -qF "READY" "$WORK/$name.log" 2>/dev/null && return 0
    sleep 0.05
    i=$((i + 1))
  done
  echo "fixture $name did not become ready:" >&2
  sed 's/^/    | /' "$WORK/$name.log" | tail -8 >&2
  return 1
}

# send_cmd <名字> <一行命令>：喂给 fixture 的 stdin（只有还在读 stdin 的模式
# 能用 —— prof 模式；池子被冻住的 stuck 模式写进去会阻塞，别对它用）。
send_cmd() {
  printf '%s\n' "$2" >"$WORK/$1.fifo"
}

ok() { echo "PASS - $1" >>"$LOG"; }
bad() { echo "FAIL - $1 ($2)" >>"$LOG"; }

# attach_run <args...>：跑一次 CLI，把 rc / stdout / stderr 留在 RC / OUT / ERR。
attach_run() {
  "$PROJECT_DIR/tinyactor" attach "$@" >"$WORK/last.out" 2>"$WORK/last.err"
  RC=$?
  OUT="$(cat "$WORK/last.out")"
  ERR="$(cat "$WORK/last.err")"
}

# attach_pipe <stdin 文本> <args...>：REPL，命令从管道喂（非 tty ⇒ 无提示符）。
attach_pipe() {
  local feed="$1"; shift
  printf '%b' "$feed" >"$WORK/last.in"
  "$PROJECT_DIR/tinyactor" attach "$@" <"$WORK/last.in" >"$WORK/last.out" 2>"$WORK/last.err"
  RC=$?
  OUT="$(cat "$WORK/last.out")"
  ERR="$(cat "$WORK/last.err")"
}

# verdict <用例名> <期望 rc> <stdout 必含|-> <stderr 必含|->：断言落在 RC/OUT/ERR 上。
verdict() {
  local case="$1" wrc="$2" wout="$3" werr="$4"
  if [ "$RC" != "$wrc" ]; then
    bad "$case" "rc=$RC want $wrc; err=[$(printf '%s' "$ERR" | head -1)]"
  elif [ "$wout" != "-" ] && ! printf '%s' "$OUT" | grep -qF -- "$wout"; then
    bad "$case" "stdout lacks [$wout]: [$(printf '%s' "$OUT" | head -2 | tr '\n' '|')]"
  elif [ "$werr" != "-" ] && ! printf '%s' "$ERR" | grep -qF -- "$werr"; then
    bad "$case" "stderr lacks [$werr]: [$(printf '%s' "$ERR" | head -2 | tr '\n' '|')]"
  else
    ok "$case"
  fi
}

# ---------------------------------------------------------------- 起夹具

SOCK_M="$WORK/m.sock"    # meta：parked / wait_io / running / 死掉的，命令齐全
SOCK_O="$WORK/o.sock"    # oom：启动时打两次 'oom（留最近一份报告）
SOCK_P="$WORK/p.sock"    # prof：普通进程，flame 自己开自己关
SOCK_PP="$WORK/pp.sock"  # prof + --profile：已经在采（谁开的谁关）
SOCK_S="$WORK/s.sock"    # stuck + 1 worker：场景 7（池子被 flock 冻住）
SOCK_F="$WORK/f.sock"    # 假服务端（describe 回 protocol 2）

fixtures_ok=1
start_fixture meta "$SOCK_M" "$TAVM" -q "$FIXTURE" meta "$SOCK_M" || fixtures_ok=0
start_fixture oom "$SOCK_O" "$TAVM" -q "$FIXTURE" oom "$SOCK_O" || fixtures_ok=0
start_fixture prof "$SOCK_P" "$TAVM" -q "$FIXTURE" prof "$SOCK_P" || fixtures_ok=0
start_fixture profiled "$SOCK_PP" "$TAVM" "--profile=$WORK/pp.prof" -q "$FIXTURE" prof "$SOCK_PP" || fixtures_ok=0
start_fixture stuck "$SOCK_S" env NWORKERS=1 "$TAVM" -q "$FIXTURE" stuck "$SOCK_S" || fixtures_ok=0
start_fixture fake "$SOCK_F" "$TAVM" -q "$WORK/fake_server.tabc" "$SOCK_F" || fixtures_ok=0

if [ "$fixtures_ok" -ne 1 ]; then
  echo -e "${RED}❌ FAIL${NC} (a fixture did not start)"
  sed 's/^/    | /' "$WORK"/*.log 2>/dev/null | tail -20
  FAILED=$((FAILED + 1))
  FAILED_TESTS+=("inspect-client (fixtures)")
  print_summary
  exit 1
fi

# ---------------------------------------------------------------- --json 形态

# REPL 式 --json：喂 JSON 行，一行一问一行答。
attach_pipe '{"jsonrpc":"2.0","id":1,"method":"describe"}\n{"jsonrpc":"2.0","id":2,"method":"vm.stats"}\n' \
  "$SOCK_M" --json
nlines=$(wc -l <"$WORK/last.out" | tr -d ' ')
if [ "$RC" = 0 ] && [ "$nlines" = 2 ] \
   && printf '%s' "$OUT" | head -1 | grep -qF '"protocol":1' \
   && printf '%s' "$OUT" | tail -1 | grep -qF '"active_procs"'; then
  ok json-repl
else
  bad json-repl "rc=$RC lines=$nlines out=[$(printf '%s' "$OUT" | head -2 | cut -c1-120 | tr '\n' '|')]"
fi

# 一次性 --json：给方法名，回一行包好的 JSON-RPC。
attach_run "$SOCK_M" --json vm.stats
verdict json-oneshot 0 '"jsonrpc":"2.0"' -

# 一次性 --json + 服务端拒绝：仍是一行合法 JSON，但退出码 1。
attach_run "$SOCK_M" --json where 999
if [ "$RC" = 1 ] && printf '%s' "$OUT" | grep -qF '"error"' \
   && printf '%s' "$OUT" | grep -qF -- '-32602'; then
  ok json-error-exit1
else
  bad json-error-exit1 "rc=$RC out=[$(printf '%s' "$OUT" | cut -c1-120)]"
fi

# 假服务端：describe 回 protocol 2 ⇒ 客户端不许猜，退出非 0 并说明。
attach_run "$SOCK_F" ps
verdict fake-server-protocol 2 - "protocol"

# 连不上（socket 文件在但没人听）也必须是 2，且说人话。
attach_run "$WORK/nope.sock" vm
verdict no-socket 2 - "attach:"

# ---------------------------------------------------------------- 一次性命令

attach_run "$SOCK_M" ps
verdict oneshot-ps 0 "STATE" -

attach_run "$SOCK_M" where 1
verdict oneshot-where 0 "frames:" -

# WAIT_IO 的 actor：pin 不住栈 ⇒ exact:false 必须醒目打出来，不许静默。
attach_run "$SOCK_M" where 2
if [ "$RC" = 0 ] && printf '%s' "$OUT" | grep -qF "exact: false" \
   && printf '%s' "$OUT" | grep -qF "! exact:"; then
  ok oneshot-where-exact-false
else
  bad oneshot-where-exact-false "rc=$RC out=[$(printf '%s' "$OUT" | head -3 | tr '\n' '|')]"
fi

# 原始方法名 + --pid：这一层就是 §5.5 的方法表，不是子命令。
attach_run "$SOCK_M" proc.info --pid 1
verdict oneshot-raw-method 0 "state" -

attach_run "$SOCK_M" dump --limit 2
verdict oneshot-dump-truncated 0 "! truncated: true" -

# 截断的另一处来源：`--limit` 截了 actor 列表（不是服务端的 truncated）——
# 一样要醒目。
attach_run "$SOCK_M" ps --limit 2
verdict oneshot-ps-limit-truncated 0 "! truncated: true — 还有更多 actor" -

attach_run "$SOCK_M" mem
verdict oneshot-mem 0 "peak_rss_bytes" -

attach_run "$SOCK_M" mem 1
verdict oneshot-mem-pid 0 "total" -

# leak 差分：两次采样之间没涨 ⇒ 「无变化」；涨了 ⇒ +/− 行。
attach_run "$SOCK_M" mem 1 --diff 0.2s
if [ "$RC" = 0 ] && [ -n "$OUT" ] && { printf '%s' "$OUT" | grep -qF "无变化" \
   || printf '%s' "$OUT" | grep -qE '^[+-]'; }; then
  ok oneshot-mem-diff
else
  bad oneshot-mem-diff "rc=$RC out=[$(printf '%s' "$OUT" | head -3 | tr '\n' '|')]"
fi

attach_run "$SOCK_M" oom
verdict oneshot-oom-none 0 "report null" -

# 有报告的那条路：多行照排 + ts 是 §5.9 例 6 的 ISO 形状。
attach_run "$SOCK_O" oom
if [ "$RC" = 0 ] && printf '%s' "$OUT" | grep -qF "** CRASH pid" \
   && printf '%s' "$OUT" | grep -qF "truncated false" \
   && printf '%s' "$OUT" | grep -qE '^ts [0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}\.[0-9]{3}Z'; then
  ok oneshot-oom-report
else
  bad oneshot-oom-report "rc=$RC out=[$(printf '%s' "$OUT" | head -2 | tr '\n' '|')]"
fi

attach_run "$SOCK_M" vm
verdict oneshot-vm 0 "active_procs" -

attach_run "$SOCK_M" events
verdict oneshot-events 0 "sink" -

TRACE_DIR="$WORK/tr"
attach_run "$SOCK_M" events on sched,gc --out "$TRACE_DIR"
if [ "$RC" = 0 ] && printf '%s' "$OUT" | grep -qF "groups" \
   && ls "$TRACE_DIR"/trace-*.bin >/dev/null 2>&1; then
  ok oneshot-events-on
else
  bad oneshot-events-on "rc=$RC out=[$(printf '%s' "$OUT" | head -3 | tr '\n' '|')] files=[$(ls "$TRACE_DIR" 2>/dev/null | tr '\n' ' ')]"
fi

attach_run "$SOCK_M" events off
verdict oneshot-events-off 0 - -

# 坏参数：本地就挡下来（rc=2，stderr 两行含 usage），不发给服务端。
attach_run "$SOCK_M" ps --bogus
if [ "$RC" = 2 ] && [ -z "$OUT" ] && printf '%s' "$ERR" | grep -qF "usage:"; then
  ok oneshot-bad-flag
else
  bad oneshot-bad-flag "rc=$RC out=[$OUT] err=[$(printf '%s' "$ERR" | tr '\n' '|')]"
fi

# 不存在的 pid：服务端 -32602 → rc=1 且说「没有这个 pid」。
attach_run "$SOCK_M" where 999
verdict oneshot-missing-pid 1 - "没有这个 pid"

# ---------------------------------------------------------------- REPL

# 抬头一行 + `vm` + `where` + `?`（命令表）+ 未知子命令（本地挡）+ 未知方法
# `vm.bogus`（发给服务端 → -32601，循环不被打断）。
attach_pipe 'vm\nwhere 1\n?\nvm.bogus\nbogus\nquit\n' "$SOCK_M"
if [ "$RC" = 0 ] \
   && printf '%s' "$OUT" | head -1 | grep -qF "tinyactor inspect · protocol 1 ·" \
   && printf '%s' "$OUT" | grep -qF "active_procs" \
   && printf '%s' "$OUT" | grep -qF "frames:" \
   && printf '%s' "$OUT" | grep -qF "flame" \
   && printf '%s' "$ERR" | grep -qF "服务端拒绝（-32601）" \
   && printf '%s' "$ERR" | grep -qF "unknown subcommand bogus"; then
  ok repl-basic
else
  bad repl-basic "rc=$RC out=[$(printf '%s' "$OUT" | head -4 | tr '\n' '|')] err=[$(printf '%s' "$ERR" | head -2 | tr '\n' '|')]"
fi

# 客户端收到 EOF 之后不再发命令：stdin 读完就干净退出 0（§5.9 例 8 的
# `echo "mem 91" | tinyactor attach` 就是这条路，不许报错）。
attach_pipe 'vm\n' "$SOCK_M"
if [ "$RC" = 0 ] && ! printf '%s' "$ERR" | grep -qF "进程已退出"; then
  ok repl-stdin-eof-clean
else
  bad repl-stdin-eof-clean "rc=$RC err=[$(printf '%s' "$ERR" | head -2 | tr '\n' '|')]"
fi

# 对端关连接（进程退出了）：第二条命令必须报「进程已退出」并退出非 0。
# 这里必须 kill -9 而不是 SIGTERM：优雅退出时服务端会先回一句 -32002
# 「vm is stopping」，那是服务端还活着在说话，不是连接断了。
SOCK_E="$WORK/e.sock"
start_fixture eof "$SOCK_E" "$TAVM" -q "$FIXTURE" meta "$SOCK_E" || fixtures_ok=0
{ printf 'vm\n'; sleep 1; printf 'vm\n'; } | "$PROJECT_DIR/tinyactor" attach "$SOCK_E" \
  >"$WORK/last.out" 2>"$WORK/last.err" &
eof_pid=$!
sleep 0.4
disown "${FIXPID_eof:-0}" 2>/dev/null
kill -9 "${FIXPID_eof:-0}" 2>/dev/null
wait "$eof_pid"; RC=$?
OUT="$(cat "$WORK/last.out")"
ERR="$(cat "$WORK/last.err")"
verdict repl-peer-eof 2 - "进程已退出"

# truncated 必须醒目：这是「不许静默」那一半，REPL 和一次性都得有。
attach_pipe 'dump --limit 2\nquit\n' "$SOCK_M"
if [ "$RC" = 0 ] && printf '%s' "$OUT" | grep -qF "! truncated: true"; then
  ok repl-truncated
else
  bad repl-truncated "rc=$RC out=[$(printf '%s' "$OUT" | head -4 | tr '\n' '|')]"
fi

# ---------------------------------------------------------------- flame

# 自己开的：prof.start → 等武装 → 等够秒 → prof.dump → 自己 prof.stop。
send_cmd prof 'spin 3000'
F1="$WORK/f1"
attach_run "$SOCK_P" flame cpu 0.5s --out "$F1"
if [ "$RC" = 0 ] && printf '%s' "$OUT" | grep -qF "%" \
   && printf '%s' "$OUT" | grep -qF "speedscope" \
   && ls "$F1"/prof-*.json >/dev/null 2>&1 && ls "$F1"/prof-*.folded >/dev/null 2>&1; then
  ok flame-cpu-files
else
  bad flame-cpu-files "rc=$RC out=[$(printf '%s' "$OUT" | head -3 | tr '\n' '|')] files=[$(ls "$F1" 2>/dev/null | tr '\n' ' ')]"
fi

# 自己开的自己关：收图之后两个门都回到 false。
attach_run "$SOCK_P" --json prof.status
if [ "$RC" = 0 ] && printf '%s' "$OUT" | grep -qF '"cpu_armed":false' \
   && printf '%s' "$OUT" | grep -qF '"alloc_armed":false'; then
  ok flame-cpu-disarmed
else
  bad flame-cpu-disarmed "rc=$RC out=[$(printf '%s' "$OUT" | cut -c1-160)]"
fi

# alloc 那一半：--sample 直传 alloc_sample_bytes，产物是 alloc-*。
send_cmd prof 'alloc 200000'
F2="$WORK/f2"
attach_run "$SOCK_P" flame alloc 0.5s --sample 4096 --out "$F2"
if [ "$RC" = 0 ] && printf '%s' "$OUT" | grep -qF "speedscope" \
   && ls "$F2"/alloc-*.json >/dev/null 2>&1 && ls "$F2"/alloc-*.folded >/dev/null 2>&1; then
  ok flame-alloc-files
else
  bad flame-alloc-files "rc=$RC out=[$(printf '%s' "$OUT" | head -3 | tr '\n' '|')] files=[$(ls "$F2" 2>/dev/null | tr '\n' ' ')]"
fi

# 别人开的（--profile）：只 dump 不 stop —— 谁开的谁关，我们没开就不许停。
send_cmd profiled 'spin 3000'
F3="$WORK/f3"
attach_run "$SOCK_PP" flame cpu 0.3s --out "$F3"
if [ "$RC" = 0 ] && printf '%s' "$OUT" | grep -qF "这个进程已经在采" \
   && ls "$F3"/prof-*.json >/dev/null 2>&1; then
  ok flame-preexisting-dump-only
else
  bad flame-preexisting-dump-only "rc=$RC out=[$(printf '%s' "$OUT" | head -3 | tr '\n' '|')]"
fi

attach_run "$SOCK_PP" --json prof.status
if [ "$RC" = 0 ] && printf '%s' "$OUT" | grep -qF '"cpu_armed":true'; then
  ok flame-preexisting-still-armed
else
  bad flame-preexisting-still-armed "rc=$RC out=[$(printf '%s' "$OUT" | cut -c1-160)]"
fi

# 请求的那种恰好没武装（对 --profile 进程要 alloc 图）：回那句人话 + 非 0，
# 不是静默空表。
F4="$WORK/f4"
attach_run "$SOCK_PP" flame alloc 0.3s --out "$F4"
verdict flame-alloc-not-armed 2 - "alloc 采样未武装"

# ---------------------------------------------------------------- 场景 7

# timed <命令...>：perl hi-res 钟量墙钟毫秒 + 退出码（一次输出 "<ms> <rc>"）。
# 计时区间只有被测命令本身：perl 自己的启动在 t0 之前。
timed() { # <outfile> <命令...> → stdout "<ms> <rc>"，被测命令的 stdout 落 <outfile>
  local f="$1"; shift
  perl -MTime::HiRes=time -e '
    my $f = shift @ARGV;
    open(my $save, ">&", \*STDOUT) or die "dup: $!";
    open(STDOUT, ">", $f) or die "open $f: $!";
    my $t0 = time;
    my $rc = system(@ARGV);
    my $ms = (time - $t0) * 1000;
    open(STDOUT, ">&", $save) or die "restore: $!";
    my $code = $rc == -1 ? -1 : ($rc & 127) ? 128 + ($rc & 127) : ($rc >> 8);
    printf "%.1f %d", $ms, $code;
  ' -- "$f" "$@"
}

s7=""
s7_ok=1
for pair in "vm:vm" "ps:ps" "where:where 1"; do
  cname="${pair%%:*}"
  cargs="${pair#*:}"
  # shellcheck disable=SC2086
  res="$(timed "$WORK/s7-$cname.out" "$PROJECT_DIR/tinyactor" attach "$SOCK_S" $cargs)"
  ms="${res%% *}"
  rc="${res##* }"
  s7="$s7 $cname=${ms}ms"
  [ "$rc" = 0 ] || s7_ok=0
done
if [ "$s7_ok" = 1 ]; then
  ok "scenario7-single-worker ($s7)"
else
  bad scenario7-single-worker "rc!=0:$s7"
fi

# ---------------------------------------------------------------- CLI 外观

"$PROJECT_DIR/tinyactor" >"$WORK/usage.out" 2>"$WORK/usage.err"
if grep -qF "attach <socket-path>" "$WORK/usage.err"; then
  ok cli-usage-line
else
  bad cli-usage-line "usage() has no attach line"
fi

attach_run
if [ "$RC" = 2 ] && printf '%s' "$ERR" | grep -qF "socket path"; then
  ok cli-no-args
else
  bad cli-no-args "rc=$RC err=[$(printf '%s' "$ERR" | head -1)]"
fi

# ---------------------------------------------------------------- 判决

reports="$(sanitizer_reports "$LOG")"
if [ -z "$(grep -F "FAIL - " "$LOG")" ] && [ -z "$reports" ]; then
  grep -F "PASS - " "$LOG"
  npass="$(grep -cF "PASS - " "$LOG")"
  echo -e "${GREEN}✅ PASS${NC} (inspect-client: $npass cases: 3 call shapes + flame 谁开的谁关 + fake protocol + scenario 7)"
  PASSED=$((PASSED + 1))
else
  echo -e "${RED}❌ FAIL${NC} (inspect-client: $(grep -cF 'FAIL - ' "$LOG") failed)"
  sed 's/^/    | /' "$LOG"
  print_fail_context "$LOG"
  FAILED=$((FAILED + 1))
  FAILED_TESTS+=("inspect-client")
fi

print_summary
[ "$FAILED" -eq 0 ]