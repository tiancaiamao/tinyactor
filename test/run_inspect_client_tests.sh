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
#   - 假服务端（test/inspect/fake_server.ta，不用 python/socat）：describe 回
#     protocol 2 → 客户端必须拒绝并退出非 0；protocol 1 的合成对端（不跑调度
#     器）给「大输入 / 不守时 / 换 cwd」这些只能靠对端配合的门用：200k 行
#     `ps` / 50k 行 `--json ps` 的流式（峰值 RSS 门）、prof.start 收了却一直没
#     武装时的收尾（prof.stop）、`--out` 相对路径按客户端 cwd 解析；
#   - `--json` 信封：`ps` 的结果是真实的 {procs,truncated}（不是 null），
#     `id` 是这条命令的第一条请求；没发出过请求的命令（`?` / `quit`）不得
#     造一个 id 对不上任何请求的信封；
#   - `?` 的命令表与坏参数 usage 行同源（提示里的用法能在表里原样找到）；
#   - 场景 7：1 worker + 池子被 flock 冻住时 `vm` / `ps` / `where` 的墙钟耗时
#     （记数字，不设硬门：CI 机器忙时 100 ms 不是稳定承诺）。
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

# 假服务端：源码入库在 test/inspect/fake_server.ta（protocol 2 的负例 + protocol 1
# 的合成对端），和别的夹具一样当场编成 $WORK 下的 .tabc —— 不为一个负例引入
# python/socat 这种外部依赖，也不在 build/ 里生成源码。
if ! "$PROJECT_DIR/tinyactor" build "$SCRIPT_DIR/inspect/fake_server.ta" \
    "$WORK/fake_server.tabc" \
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

# start_fake_p1 <名字> <总行数> <arm>：起一个 protocol 1 的**合成**假服务端
# （test/inspect/fake_server.ta 的 p1 模式）。socket 记在 FAKESOCK_<名字>，
# 请求日志记在 FAKEREQ_<名字>（每个请求一行原样：断言「客户端到底发了什么」），
# 对端自己的 cwd 记在 FAKECWD_<名字>（和客户端 cwd 刻意不同：相对路径的错
# 就活在两个 cwd 的差上）。它只接一个连接就退场，所以一个用例起一个。
start_fake_p1() {
  local name="$1"; shift
  local sock="$WORK/$name.sock" cwd="$WORK/srvcwd-$name"
  mkdir -p "$cwd"
  eval "FAKESOCK_$name='$sock'"
  eval "FAKEREQ_$name='$WORK/$name.req'"
  eval "FAKECWD_$name='$cwd'"
  start_fixture "$name" "$sock" sh -c 'cd "$1" && shift && exec "$@"' sh "$cwd" \
    "$TAVM" -q "$WORK/fake_server.tabc" p1 "$sock" "$@" "$WORK/$name.req"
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
start_fixture fake "$SOCK_F" "$TAVM" -q "$WORK/fake_server.tabc" protocol2 "$SOCK_F" || fixtures_ok=0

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

# `--json ps`：信封里是**这条命令的真实结果**（合成出来的 {procs,truncated}），
# 不是 `null`；`id` 是这条命令的**第一条**请求（握手占了 1，命令从 2 起），
# 不是最后一条 —— proc.list 翻了几页就有几条。
attach_run "$SOCK_M" --json ps --limit 2
if [ "$RC" = 0 ] && printf '%s' "$OUT" | grep -qF '"id":2' \
   && printf '%s' "$OUT" | grep -qF '"procs":[' \
   && printf '%s' "$OUT" | grep -qF '"truncated":true' \
   && ! printf '%s' "$OUT" | grep -qF '"result":null' \
   && ! printf '%s' "$OUT" | grep -qF '"id":3'; then
  ok json-ps-result
else
  bad json-ps-result "rc=$RC out=[$(printf '%s' "$OUT" | cut -c1-160)]"
fi

# 两条请求的命令（proc.info + proc.stack）：信封 id 仍是第一条（2），不是 3。
attach_run "$SOCK_M" --json where 1
if [ "$RC" = 0 ] && printf '%s' "$OUT" | grep -qF '"id":2' \
   && ! printf '%s' "$OUT" | grep -qF '"id":3'; then
  ok json-envelope-first-id
else
  bad json-envelope-first-id "rc=$RC out=[$(printf '%s' "$OUT" | cut -c1-120)]"
fi

# 没发出过请求的命令（`?` 只打用法，`quit` 直接走）就没有回包 —— 不许造一个
# id 对不上任何请求的信封（`{"id":2,…,"result":null}` 是假的：服务端从没收到
# 过 id=2 的那条请求）。
attach_run "$SOCK_M" --json '?'
help_rc=$RC; help_out=$OUT
attach_run "$SOCK_M" --json quit
if [ "$help_rc" = 0 ] && [ "$RC" = 0 ] && [ -z "$help_out" ] && [ -z "$OUT" ]; then
  ok json-no-request-no-envelope
else
  bad json-no-request-no-envelope "? rc=$help_rc out=[$(printf '%s' "$help_out" | cut -c1-80)] quit rc=$RC out=[$(printf '%s' "$OUT" | cut -c1-80)]"
fi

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
   || printf '%s' "$OUT" | grep -qE '^ *[+-]'; }; then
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

# `?` 的命令表与坏参数提示里的 usage 行由**同一份**子命令表生成：提示给出的
# 用法必须能在 `?` 的表里原样找到（两处手抄迟早漂移）。
attach_pipe '?\nps --bogus\nflame nope\nmem 1 --diff xyz\nevents on bogus\nquit\n' "$SOCK_M"
conv_ok=1
conv_detail=""
for c in ps flame mem events; do
  syn="$(grep -F "usage: tinyactor attach <sock> $c " "$WORK/last.err" | head -1 \
    | sed 's|.*usage: tinyactor attach <sock> ||')"
  if [ -z "$syn" ] || ! grep -qF "  $syn" "$WORK/last.out"; then
    conv_ok=0
    conv_detail="$conv_detail $c=[$syn]"
  fi
done
if [ "$RC" = 0 ] && [ "$conv_ok" = 1 ]; then
  ok usage-table-converge
else
  bad usage-table-converge "rc=$RC missing:$conv_detail"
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

# ---------------------------------------------------- 合成对端：规模 / 路径 / 超时

# 200k 行的对端 + 客户端 RSS 门：`ps` 必须**流式**（一页一页 filter → 表格 →
# 打），不许把行攒起来。攒的那条路在 200k 行就把客户端自己的 arena（64 MiB）
# 撑爆了（0 行输出 + rc=1）；流式只占一页，峰值 RSS 也就几 MB。
if start_fake_p1 big 200000 0; then
  maxrss=0
  "$PROJECT_DIR/tinyactor" attach "$FAKESOCK_big" ps \
    >"$WORK/ps200k.out" 2>"$WORK/ps200k.err" &
  cpid=$!
  while kill -0 "$cpid" 2>/dev/null; do
    r="$(ps -o rss= -p "$cpid" 2>/dev/null | tr -d ' ')"
    if [ -n "$r" ] && [ "$r" -gt "$maxrss" ]; then maxrss="$r"; fi
    sleep 0.2
  done
  wait "$cpid"; RC=$?
  nlines="$(wc -l <"$WORK/ps200k.out" | tr -d ' ')"
  if [ "$RC" = 0 ] && [ "$nlines" = 200001 ] && [ "${maxrss:-0}" -lt 122880 ] \
     && ! grep -qF "truncated" "$WORK/ps200k.out"; then
    ok "ps-stream-200k (rows=200000 peak_rss=${maxrss}KB < 122880KB)"
  else
    bad ps-stream-200k "rc=$RC lines=$nlines peak_rss=${maxrss}KB out=[$(head -1 "$WORK/ps200k.out")] err=[$(head -1 "$WORK/ps200k.err")]"
  fi
else
  bad ps-stream-200k "fake p1 big did not start"
fi

# `--json ps` 同一条门：一个信封是一份文档（§5.9 例 8），所以它**分片打**
# —— 前缀 → 每页的元素（逗号相接）→ 尾巴。攒着打的那条路在 50k 行就把客户端
# 自己的 64 MiB arena 吃干（0 字节 stdout + `'oom` rc=1）。
# json_shape.py：整份 stdout 交给 json.load（多一行、少一块都算坏）后印形状。
cat >"$WORK/json_shape.py" <<'PY'
import json, sys
try:
    with open(sys.argv[1]) as f:
        doc = json.load(f)
except Exception as e:
    print("bad-json: %s" % e)
    sys.exit(0)
res = doc.get("result") if isinstance(doc, dict) else None
if not isinstance(res, dict):
    print("bad-shape: no result object")
    sys.exit(0)
print("id=%s jsonrpc=%s n=%d truncated=%s" % (
    doc.get("id"), doc.get("jsonrpc"), len(res.get("procs") or []),
    "true" if res.get("truncated") else "false"))
PY

if start_fake_p1 bigj 50000 0; then
  maxrss=0
  "$PROJECT_DIR/tinyactor" attach "$FAKESOCK_bigj" --json ps \
    >"$WORK/psj50k.out" 2>"$WORK/psj50k.err" &
  cpid=$!
  while kill -0 "$cpid" 2>/dev/null; do
    r="$(ps -o rss= -p "$cpid" 2>/dev/null | tr -d ' ')"
    if [ -n "$r" ] && [ "$r" -gt "$maxrss" ]; then maxrss="$r"; fi
    sleep 0.2
  done
  wait "$cpid"; RC=$?
  shape="$(python3 "$WORK/json_shape.py" "$WORK/psj50k.out" 2>&1)"
  if [ "$RC" = 0 ] && [ "$shape" = "id=2 jsonrpc=2.0 n=50000 truncated=false" ] \
     && [ "${maxrss:-0}" -lt 122880 ]; then
    ok "json-ps-stream-50k (procs=50000 peak_rss=${maxrss}KB < 122880KB)"
  else
    bad json-ps-stream-50k "rc=$RC shape=[$shape] peak_rss=${maxrss}KB bytes=$(wc -c <"$WORK/psj50k.out" | tr -d ' ') err=[$(head -1 "$WORK/psj50k.err")]"
  fi
else
  bad json-ps-stream-50k "fake p1 bigj did not start"
fi

# 小规模那两条规则：`--limit` 截断 ⇒ truncated:true；翻完了 ⇒ truncated:false
# （同一份形状检查，形状被上面那个 json_shape.py 钉死）。
json_ps_case() { # <用例名> <假服务端名> <总行数> <期望形状> [attach 参数...]
  local cname="$1" fname="$2" total="$3" want="$4"; shift 4
  if ! start_fake_p1 "$fname" "$total" 0; then
    bad "$cname" "fake p1 $fname did not start"
    return
  fi
  local sock shape
  eval "sock=\$FAKESOCK_$fname"
  "$PROJECT_DIR/tinyactor" attach "$sock" --json ps "$@" \
    >"$WORK/$cname.out" 2>"$WORK/$cname.err"
  RC=$?
  shape="$(python3 "$WORK/json_shape.py" "$WORK/$cname.out" 2>&1)"
  if [ "$RC" = 0 ] && [ "$shape" = "$want" ]; then
    ok "$cname ($shape)"
  else
    bad "$cname" "rc=$RC shape=[$shape] want=[$want] err=[$(head -1 "$WORK/$cname.err")]"
  fi
}

json_ps_case json-ps-limit-capped 100lim 100 "id=2 jsonrpc=2.0 n=30 truncated=true" --limit 30
json_ps_case json-ps-truncated-false 100full 100 "id=2 jsonrpc=2.0 n=100 truncated=false"

# `--out` 的相对路径按**客户端** cwd 解析（写进 params.dir 的已是绝对路径）：
# 两边 cwd 不同时，文件该落在敲命令的地方，服务端 cwd 下不许被建出空目录。
# 默认值（ta-trace / ta-flame）同理。
CWD_DIR="$WORK/cwd"
mkdir -p "$CWD_DIR"
# 物理路径：客户端 fs.cwd() 给的是 pwd -P 那一份（macOS 上 /var → /private/var）。
CWD_DIR="$(cd "$CWD_DIR" && pwd -P)"

# out_dir_case <用例名> <假服务端名字> <期望目录名> <期望 params.dir> <命令...>
out_dir_case() {
  local cname="$1" fname="$2" want="$3" wantdir="$4"; shift 4
  local sock req
  eval "sock=\$FAKESOCK_$fname"
  eval "req=\$FAKEREQ_$fname"
  ( cd "$CWD_DIR" && "$PROJECT_DIR/tinyactor" attach "$sock" "$@" ) \
    >"$WORK/last.out" 2>"$WORK/last.err"
  RC=$?
  local scwd
  eval "scwd=\$FAKECWD_$fname"
  if [ "$RC" = 0 ] && [ -d "$CWD_DIR/$want" ] && grep -qF "\"dir\":\"$wantdir\"" "$req" \
     && [ ! -e "$scwd/$want" ]; then
    ok "$cname"
  else
    bad "$cname" "rc=$RC dir=$want insrv=$([ -e "$scwd/$want" ] && echo yes || echo no) got=[$(grep -oE '"dir":"[^"]*"' "$req" 2>/dev/null | head -1)] err=[$(head -1 "$WORK/last.err")]"
  fi
}

if start_fake_p1 ev 0 0; then
  out_dir_case out-dir-events-cwd ev tr "$CWD_DIR/tr" events on sched --out tr
else
  bad out-dir-events-cwd "fake p1 ev did not start"
fi

if start_fake_p1 evdef 0 0; then
  out_dir_case out-dir-events-default evdef ta-trace "$CWD_DIR/ta-trace" events on sched
else
  bad out-dir-events-default "fake p1 evdef did not start"
fi

if start_fake_p1 fl 0 1; then
  out_dir_case out-dir-flame-cwd fl fl "$CWD_DIR/fl" flame cpu 0.3s --out fl
else
  bad out-dir-flame-cwd "fake p1 fl did not start"
fi

if start_fake_p1 fldef 0 1; then
  out_dir_case out-dir-flame-default fldef ta-flame "$CWD_DIR/ta-flame" flame cpu 0.3s
else
  bad out-dir-flame-default "fake p1 fldef did not start"
fi

# prof.start 收了却一直没武装的对端：等到超时也不能把那一轮采集留成孤儿 ——
# 收尾补一刀 prof.stop（幂等），并说清这是「已尝试停止」。
if start_fake_p1 tmo 0 0; then
  attach_run "$FAKESOCK_tmo" flame cpu 1s --out "$WORK/tmo-out"
  if [ "$RC" = 2 ] && printf '%s' "$ERR" | grep -qF "已尝试停止" \
     && grep -qF '"method":"prof.stop"' "$FAKEREQ_tmo"; then
    ok flame-timeout-stops
  else
    bad flame-timeout-stops "rc=$RC err=[$(printf '%s' "$ERR" | head -2 | tr '\n' '|')] stops=[$(grep -cF '"method":"prof.stop"' "$FAKEREQ_tmo" 2>/dev/null)]"
  fi
else
  bad flame-timeout-stops "fake p1 tmo did not start"
fi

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

# ------------------------------------------------------- §5.9 样例 1–8 + §6-25/27
#
# docs/inspect-design.md §5.9 的八个「用户视角」样例各一条用例（s59-<n>-*），加
# §6 场景 25（leak 差分）与 27（flame alloc，正例 + 反例）。断言的是样例里写出来的
# 形状（字段名、记号 ! / ? / + / -、退出码），不逐字比整段文本；时序/机器相关的
# 数字（毫秒、RSS、精确字节）只在「涨没涨 / 空不空」这种结论上出现。
#
# 这一段要的夹具在用例里现起、用完 stop：stack / heap 带死循环 actor（陪跑一路烧
# CPU），trace 得等进程收场 ring 才 flush，leak / allocbig 要按用例喂消息和分配量。
# prof / oom 两个沿用上面已有的夹具。

# bytes_s：fmt_bytes 的取值形状（`-` / `12 B` / `1.2 MiB`），省得每条正则重抄。
BYTES_RE='(-|[0-9]+(\.[0-9]+)? (B|KiB|MiB|GiB))'

# trace 的解码器（例 7 验 sink 文件）：tools/trace_decode 在 TEST_DEPS 里，直接跑
# 脚本时可能还没建 —— 缺了现建一次（同 run_inspect_tests.sh）。
TRACE_DECODE="$PROJECT_DIR/tools/trace_decode"
[ -x "$TRACE_DECODE" ] || make -C "$PROJECT_DIR" tools/trace_decode >/dev/null 2>&1

# wait_log <夹具名> <文本> [第几次=1]：等到夹具日志里那行出现够次数。判据是夹具
# 自己打的回执（READY / SPUN / BIG / FED），不猜时间；10 ms 一档、上限 3 s。
wait_log() {
  local name="$1" want="$2" nth="${3:-1}" i=0 have=0
  while [ "$i" -lt 300 ]; do
    have="$(grep -cF -- "$want" "$WORK/$name.log" 2>/dev/null || true)"
    [ "${have:-0}" -ge "$nth" ] && return 0
    sleep 0.01
    i=$((i + 1))
  done
  return 1
}

# wait_gone <pid>：等进程真的没了（trace 的 ring 要等进程收场才 flush）。10 ms
# 一档、上限 5 s。
wait_gone() {
  local pid="$1" i=0
  while [ "$i" -lt 500 ]; do
    kill -0 "$pid" 2>/dev/null || return 0
    sleep 0.01
    i=$((i + 1))
  done
  return 1
}

# ge <数> <门限>：浮点比大小（bash 3.2 没有浮点算术；pct 是浮点）。
ge() { awk -v a="$1" -v b="$2" 'BEGIN { exit !(a + 0 >= b + 0) }'; }

# json_int <json 片段> <键>：这段里该键的第一个整数值（没有 → -1）。
json_int() {
  local v
  v="$(printf '%s' "$1" | grep -oE "\"$2\":[0-9]+" | head -1)"
  printf '%s' "${v#*:}" | grep -E '^[0-9]+$' || echo -1
}

# bytes_token <events 的输出>：抠 `dropped N   bytes <字节>` 那一行的字节格。
bytes_token() { printf '%s' "$1" | sed -nE 's/^dropped [0-9]+ +bytes (.+)$/\1/p' | head -1; }

# ---- §5.9 例 1：卡住了，谁卡在哪 —— ps 看到 wait_recv，where 给三段 + 缩进的 frames。
# stack 夹具里链式 parked 的那个叫 chain（pid 2）：帧名来自 .tabc 名字表，链尾是
# `run_stack>lambda#<fid>`（§5.9 例 1 的 `worker_recv>lambda#3` 那个形状）。
SOCK_ST="$WORK/st.sock"
if ! start_fixture stack "$SOCK_ST" "$TAVM" -q "$FIXTURE" stack "$SOCK_ST"; then
  bad s59-1-parked-where-frames "stack fixture did not start"
else
  attach_run "$SOCK_ST" ps
  ps_ok=1
  printf '%s' "$OUT" | grep -qE '^PID +STATE +NAME +MBLK / MB +ARENA +HEAP$' || ps_ok=0
  printf '%s' "$OUT" | grep -qE "^2 +wait_recv +chain +0 / 0 B +$BYTES_RE +$BYTES_RE\$" || ps_ok=0
  attach_run "$SOCK_ST" where 2
  if [ "$RC" = 0 ] && [ "$ps_ok" = 1 ] \
     && printf '%s' "$OUT" | grep -qE '^pid 2 +chain +state wait_recv +exact true$' \
     && printf '%s' "$OUT" | grep -qE "^  arena $BYTES_RE +heap_used $BYTES_RE +gc_trigger $BYTES_RE +gc_pending (true|false)\$" \
     && printf '%s' "$OUT" | grep -qE "^  mbox [0-9]+ msgs / $BYTES_RE +recv_deadline_ms (-|[0-9,]+) +watchers \[[0-9, ]*\]\$" \
     && printf '%s' "$OUT" | grep -qE '^  frames:$' \
     && printf '%s' "$OUT" | grep -qE '^    park_leaf$' \
     && printf '%s' "$OUT" | grep -qE '^    stack_mid$' \
     && printf '%s' "$OUT" | grep -qE '^    run_stack>lambda#[0-9]+$'; then
    ok s59-1-parked-where-frames
  else
    bad s59-1-parked-where-frames "rc=$RC ps_ok=$ps_ok out=[$(printf '%s' "$OUT" | head -6 | tr '\n' '|')]"
  fi
fi

# ---- §5.9 例 2：有个 actor 在空转 —— ps --state running 挑出来，flame cpu 的 top 就是它。
# RUNNING 不给栈（§5.3），但 CPU 采样自己在切片边界取栈 ⇒ 整张图被它的那条占满。
send_cmd prof 'spin 2900'
if ! wait_log prof 'SPUN 2900'; then
  bad s59-2-running-flame-cpu "prof fixture did not spawn the spinner"
else
  # 刚 spawn 的 actor 还没被调度器认领时 ps 里还看不到 running —— 轮询到看见为止
  # （判据是 ps 的输出本身，上限 1 s）。
  running_ok=0
  i=0
  while [ "$i" -lt 20 ]; do
    attach_run "$SOCK_P" ps --state running
    if [ "$RC" = 0 ] && printf '%s' "$OUT" | grep -qE '^[0-9]+ +running +'; then
      running_ok=1
      break
    fi
    sleep 0.05
    i=$((i + 1))
  done
  F_CPU="$WORK/s59-2"
  attach_run "$SOCK_P" flame cpu 0.5s --out "$F_CPU"
  pct="$(printf '%s' "$OUT" | grep -E '^  [0-9.]+%  +[0-9.]+(ms|s)  .*spin_until$' | head -1 \
         | sed -E 's/^  ([0-9.]+)%.*/\1/')"
  if [ "$RC" = 0 ] && [ "$running_ok" = 1 ] && [ -n "$pct" ] && ge "$pct" 50 \
     && printf '%s' "$OUT" | grep -qE '^sampling CPU for 0\.500s …$' \
     && printf '%s' "$OUT" | grep -qE '^files: .*prof-[0-9]+\.json \([1-9]' \
     && printf '%s' "$OUT" | grep -qE '^files: .*prof-[0-9]+\.folded \([1-9]' \
     && printf '%s' "$OUT" | grep -qE '^top stacks by time:$' \
     && printf '%s' "$OUT" | grep -qF "speedscope.app"; then
    ok s59-2-running-flame-cpu
  else
    bad s59-2-running-flame-cpu "rc=$RC running_ok=$running_ok pct=[$pct] out=[$(printf '%s' "$OUT" | head -5 | tr '\n' '|')]"
  fi
fi

# ---- §5.9 例 3：内存涨到 1.8 G，谁吃的 —— mem 的五个汇总字段 + 「只测到一部分」的
# 醒目记号 + TOP actors 表（heap 夹具里 spin/spin2 是 RUNNING，永远读不到堆）。
SOCK_H="$WORK/h.sock"
if ! start_fixture heap "$SOCK_H" "$TAVM" -q "$FIXTURE" heap "$SOCK_H"; then
  bad s59-3-mem-summary "heap fixture did not start"
  bad s59-4-mem-pid-histogram "heap fixture did not start"
  bad s59-4b-mem-diff-inexact-note "heap fixture did not start"
else
  attach_run "$SOCK_H" mem
  if [ "$RC" = 0 ] \
     && printf '%s' "$OUT" | grep -qE "^peak_rss_bytes +$BYTES_RE\$" \
     && printf '%s' "$OUT" | grep -qE "^arena_sum +$BYTES_RE\$" \
     && printf '%s' "$OUT" | grep -qE "^heap_used_sum +$BYTES_RE\$" \
     && printf '%s' "$OUT" | grep -qE "^mbox_bytes_total +$BYTES_RE\$" \
     && printf '%s' "$OUT" | grep -qE '^actors_measured +[0-9]+ / [0-9]+$' \
     && printf '%s' "$OUT" | grep -qF "! actors_measured != actors_total" \
     && printf '%s' "$OUT" | grep -qE '^TOP actors:$' \
     && printf '%s' "$OUT" | grep -qE '^PID +NAME +ARENA +HEAP_USED +MB$' \
     && printf '%s' "$OUT" | grep -qE "^1 +keeper +$BYTES_RE +$BYTES_RE +$BYTES_RE\$"; then
    ok s59-3-mem-summary
  else
    bad s59-3-mem-summary "rc=$RC out=[$(printf '%s' "$OUT" | head -8 | tr '\n' '|')]"
  fi

  # ---- §5.9 例 4：某个 actor 堆里到底是什么 —— 一行头（名字 / exact / total /
  # truncated）+ 类型直方图 + TOP objects（OFF 是十六进制偏移，PREVIEW 打引号）。
  attach_run "$SOCK_H" mem 1
  if [ "$RC" = 0 ] \
     && printf '%s' "$OUT" | grep -qE "^pid 1 +keeper +exact true +total [0-9,]+ objs / $BYTES_RE +\(truncated false\)\$" \
     && printf '%s' "$OUT" | grep -qE '^TYPE +OBJS +BYTES +AVG$' \
     && printf '%s' "$OUT" | grep -qE '^string +[0-9,]+ +' \
     && printf '%s' "$OUT" | grep -qE '^TOP objects$' \
     && printf '%s' "$OUT" | grep -qE '^SIZE +TYPE +OFF +PREVIEW$' \
     && printf '%s' "$OUT" | grep -qE "^$BYTES_RE +string +0x[0-9a-f]+ +\""; then
    ok s59-4-mem-pid-histogram
  else
    bad s59-4-mem-pid-histogram "rc=$RC out=[$(printf '%s' "$OUT" | head -8 | tr '\n' '|')]"
  fi

  # ---- §5.9 例 5 的反面：对 RUNNING（spin，死循环永不 recv）做差分 —— sample_once
  # 重试用尽仍 pin 不住 ⇒ 照样交付，但必须把 exact:false 醒目打出来（§5.7 不许静默），
  # 不许拿全 0 快照编「泄漏消失」级别的假差分。恒 RUNNING，这条是确定性的。
  # （这一类正是 coverage-c 里 s59-5 / s6-25 偶发「total_objs N → 0 -200」的根子：
  # 第二拍撞上 RUNNING，服务端 §5.3 只能给 exact:false 全 0，客户端不许拿它当真的。）
  # READY 行是 `READY <kpid> <spid> <rpid> <h0> …`：$3 是 small（recv 空转、pin 得
  # 住、堆本来就空），$4 才是 spin —— 恒 RUNNING、sample_once 重试用尽的那条路。
  RPID="$(awk '/^READY /{print $4; exit}' "$WORK/heap.log")"
  attach_run "$SOCK_H" mem "$RPID" --diff 0.1s
  if [ "$RC" = 0 ] \
     && printf '%s' "$OUT" | grep -qE '^sampling twice, 0\.100s apart …$' \
     && printf '%s' "$OUT" | grep -qE '^total_objs 0 → 0 ' \
     && printf '%s' "$OUT" | grep -qF '! exact: false'; then
    ok s59-4b-mem-diff-inexact-note
  else
    bad s59-4b-mem-diff-inexact-note "rc=$RC rpid=$RPID out=[$(printf '%s' "$OUT" | head -6 | tr '\n' '|')]"
  fi
  # heap 夹具带两个死循环 actor（spin / spin2）：用完收场，别烧着 CPU 陪跑。
  send_cmd heap stop
fi

GPID=""
DPID=""

# ---- §5.9 例 5：是不是在漏？谁在分 —— leak 夹具的两个 actor 都在收消息：grower 每轮
# append 进列表（活集涨、pair 涨），dropper 每轮丢掉（一个不涨）。`mem PID --diff` 的
# 差分行是两空格缩进的 `  +N × type`（§5.9 例 5 的样例、docs/debugging.md §4 都是这个
# 缩进）—— 所以判别式的 `[+-]` 前面必须允许空格（nit a：原来是 `^[+-]`，永远不中）。
SOCK_L="$WORK/l.sock"
if ! start_fixture leak "$SOCK_L" "$TAVM" -q "$FIXTURE" leak "$SOCK_L"; then
  bad s59-5-mem-diff-shape "leak fixture did not start"
else
  LPIDS="$(sed -n 's/^READY //p' "$WORK/leak.log" | head -1)"
  GPID="${LPIDS%% *}"
  DPID="${LPIDS##* }"
  send_cmd leak 'feed 3000'
  wait_log leak 'FED 3000' || true
  attach_run "$SOCK_L" mem "$GPID" --diff 0.5s
  if [ "$RC" = 0 ] \
     && printf '%s' "$OUT" | grep -qE '^sampling twice, 0\.500s apart …$' \
     && printf '%s' "$OUT" | grep -qE '^total_objs [0-9,]+ → [0-9,]+ {4}\+[0-9,]+$' \
     && printf '%s' "$OUT" | grep -qE '^ *\+[0-9,]+ × pair( +\+[0-9.,]+ (B|KiB|MiB))?$'; then
    ok s59-5-mem-diff-shape
  else
    bad s59-5-mem-diff-shape "rc=$RC gpid=$GPID out=[$(printf '%s' "$OUT" | head -5 | tr '\n' '|')]"
  fi
fi

# ---- §5.9 例 6：已经 'oom 死过一个 actor（事后才 attach）—— oom 夹具在起服务前就打
# 了两次 'oom（连续两次只留最近一份），进程没退出，事后 attach 照样读得到。
attach_run "$SOCK_O" oom
if [ "$RC" = 0 ] \
   && printf '%s' "$OUT" | grep -qE '^ts [0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}\.[0-9]{3}Z +truncated false$' \
   && printf '%s' "$OUT" | grep -qE '^\*\* CRASH pid [0-9]+ ' \
   && printf '%s' "$OUT" | grep -qF "'oom" \
   && printf '%s' "$OUT" | grep -qF "arena walk:" \
   && printf '%s' "$OUT" | grep -qE 'arena walk: .* in [0-9]+ objects' \
   && printf '%s' "$OUT" | grep -qE '^tavm: +string +[0-9.]+ (B|KiB|MiB) ' \
   && printf '%s' "$OUT" | grep -qE '^tavm: +pair +'; then
  ok s59-6-oom-after-the-fact
else
  bad s59-6-oom-after-the-fact "rc=$RC out=[$(printf '%s' "$OUT" | head -6 | tr '\n' '|')]"
fi

# ---- §5.9 例 7：打开事件流 —— events on 落 sink 目录，events 看状态，events off 关组；
# 落下来的 trace-*.bin 要能被 tools/trace_decode 解开（ring 要等进程收场才 flush，
# 所以先 stop 夹具、等进程没了再解）。
SOCK_T="$WORK/t.sock"
TRD="$WORK/tr"
if ! start_fixture trace "$SOCK_T" "$TAVM" -q "$FIXTURE" trace "$SOCK_T"; then
  bad s59-7-events-on-trace-decode "trace fixture did not start"
else
  attach_run "$SOCK_T" events on sched,gc --out "$TRD"
  b0="$(bytes_token "$OUT")"
  on_ok=1
  [ "$RC" = 0 ] || on_ok=0
  printf '%s' "$OUT" | grep -qE "^sink +$TRD\$" || on_ok=0
  printf '%s' "$OUT" | grep -qE '^groups +sched\|gc$' || on_ok=0
  printf '%s' "$OUT" | grep -qE "^dropped +0 +bytes $BYTES_RE\$" || on_ok=0
  ls "$TRD"/trace-*.bin >/dev/null 2>&1 || on_ok=0

  # 灌事件（6 个 parked actor 的 spawn / run / park），再看 events 的状态：bytes 涨了。
  send_cmd trace spawn
  wait_log trace 'SPAWNED' || true
  attach_run "$SOCK_T" events
  b1="$(bytes_token "$OUT")"
  st_ok=1
  [ "$RC" = 0 ] || st_ok=0
  printf '%s' "$OUT" | grep -qE '^groups +sched\|gc$' || st_ok=0
  printf '%s' "$OUT" | grep -qE "^dropped +0 +bytes $BYTES_RE\$" || st_ok=0
  [ "$b1" != "$b0" ] || st_ok=0

  attach_run "$SOCK_T" events off
  off_ok=1
  [ "$RC" = 0 ] || off_ok=0
  printf '%s' "$OUT" | grep -qE '^groups +-$' || off_ok=0

  # 收场 → flush → 解码。
  send_cmd trace stop
  wait_gone "$FIXPID_trace" || true
  ring="$(ls "$TRD"/trace-0*.bin 2>/dev/null | head -1)"
  "$TRACE_DECODE" "$ring" >"$WORK/s59-dec.out" 2>"$WORK/s59-dec.err"
  rc_dec=$?
  dec_ok=1
  [ "$rc_dec" = 0 ] || dec_ok=0
  grep -qE '^\{"ts_ns":[0-9]+,"file":[0-9]+,"kind":"[a-z_]+"' "$WORK/s59-dec.out" || dec_ok=0
  [ "$(grep -c '"kind":"spawn"' "$WORK/s59-dec.out")" -ge 1 ] || dec_ok=0
  [ "$(grep -c '"kind":"park"' "$WORK/s59-dec.out")" -ge 1 ] || dec_ok=0

  if [ "$on_ok" = 1 ] && [ "$st_ok" = 1 ] && [ "$off_ok" = 1 ] && [ "$dec_ok" = 1 ]; then
    ok s59-7-events-on-trace-decode
  else
    bad s59-7-events-on-trace-decode "on=$on_ok st=$st_ok off=$off_ok dec=$dec_ok b0=[$b0] b1=[$b1] ring=[$ring] decrc=$rc_dec"
  fi
fi

# ---- §5.9 例 8：脚本里一次性问完（不进 REPL）——`--json` 的三种信封形状 + 管道喂命令。
#   where → {result:{info,stack}}；mem --diff → {result:{before,after}}；
#   flame → {result:{files,top}}；`echo … | attach <sock>` 一次性跑一条。
send_cmd prof 'spin 2400'
wait_log prof 'SPUN 2400' || true
attach_run "$SOCK_ST" --json where 2
jw_ok=1
[ "$RC" = 0 ] || jw_ok=0
printf '%s' "$OUT" | grep -qF '"result":{"info":{' || jw_ok=0
printf '%s' "$OUT" | grep -qF '"stack":{' || jw_ok=0
printf '%s' "$OUT" | grep -qE '"frames":\["[^"]+"' || jw_ok=0
printf '%s' "$OUT" | grep -qF '"exact":true' || jw_ok=0

attach_run "$SOCK_L" --json mem "$GPID" --diff 0.2s
jm_ok=1
[ "$RC" = 0 ] || jm_ok=0
printf '%s' "$OUT" | grep -qF '"result":{"after":{' || jm_ok=0
printf '%s' "$OUT" | grep -qF '"before":{' || jm_ok=0
printf '%s' "$OUT" | grep -qF '"total_objs":' || jm_ok=0

F_J="$WORK/s59-8"
attach_run "$SOCK_P" --json flame cpu 0.3s --out "$F_J"
jf_ok=1
[ "$RC" = 0 ] || jf_ok=0
printf '%s' "$OUT" | grep -qF '"result":{"files":[' || jf_ok=0
printf '%s' "$OUT" | grep -qF '"top":{' || jf_ok=0
printf '%s' "$OUT" | grep -qE '"cpu":\[\{"pct":[0-9.]+,.*"stack":"[^"]*spin_until' || jf_ok=0

attach_pipe 'mem 1\n' "$SOCK_M"
jp_ok=1
[ "$RC" = 0 ] || jp_ok=0
printf '%s' "$OUT" | grep -qE "^pid 1 +recvr +exact true +total [0-9,]+ objs / $BYTES_RE +\(truncated false\)\$" || jp_ok=0

if [ "$jw_ok" = 1 ] && [ "$jm_ok" = 1 ] && [ "$jf_ok" = 1 ] && [ "$jp_ok" = 1 ]; then
  ok s59-8-oneshot-json-envelope
else
  bad s59-8-oneshot-json-envelope "where=$jw_ok memdiff=$jm_ok flame=$jf_ok pipe=$jp_ok rc=$RC"
fi
# stack 夹具到这儿最后一次用（where 用了两处）——收场。
send_cmd stack stop

# ---- §6-25：leak 差分 ——「每轮 recv 后丢掉」vs「append 进自己的列表」。
# 文本看差分行，原始回包看 before/after 的 total_objs 数值（不是形状，是真涨）。
send_cmd leak 'feed 3000'
wait_log leak 'FED 3000' 2 || true
attach_run "$SOCK_L" mem "$GPID" --diff 0.5s
s625_txt=1
[ "$RC" = 0 ] || s625_txt=0
printf '%s' "$OUT" | grep -qE '^ *\+[0-9,]+ × pair' || s625_txt=0

attach_run "$SOCK_L" --json mem "$GPID" --diff 0.5s
# 信封是 {result:{after,before}}：按 `"before":` 切开，两半各挖自己的 total_objs，
# 不看键序（json.write 按键名排序，那样断言就锁死了实现）。
g_after="$(json_int "${OUT%%\"before\":*}" total_objs)"
g_before="$(json_int "\"before\":${OUT#*\"before\":}" total_objs)"

attach_run "$SOCK_L" --json mem "$DPID" --diff 0.5s
d_after="$(json_int "${OUT%%\"before\":*}" total_objs)"
d_before="$(json_int "\"before\":${OUT#*\"before\":}" total_objs)"

if [ "$s625_txt" = 1 ] && [ "$RC" = 0 ] && [ "$g_after" -gt "$g_before" ] \
   && [ "$d_after" = "$d_before" ]; then
  ok s6-25-leak-diff-grow-vs-drop
else
  bad s6-25-leak-diff-grow-vs-drop "txt=$s625_txt grow=${g_before}→${g_after} drop=${d_before}→${d_after}"
fi
send_cmd leak stop

# ---- §6-27：flame alloc —— 正例（每 epoch 的分配量 > 2^shift，默认 256 KiB 档采得到）
# 与反例（每轮只分 4 KiB 就丢的小 actor 在默认档下恒 0 样本 ⇒ 客户端必须给出空图提示，
# §7-25）。夹具：`big <n>` = 每轮 1 MiB、n 轮；`small <n>` = 每轮 4 KiB 就丢、n 轮。
SOCK_A="$WORK/a.sock"
if ! start_fixture allocbig "$SOCK_A" "$TAVM" -q "$FIXTURE" allocbig "$SOCK_A"; then
  bad s6-27-flame-alloc-256k-bands "allocbig fixture did not start"
  bad s6-27-flame-alloc-small-empty "allocbig fixture did not start"
else
  F_BIG="$WORK/s627-big"
  send_cmd allocbig 'big 200'
  wait_log allocbig 'BIG 200' || true
  attach_run "$SOCK_A" flame alloc 0.5s --out "$F_BIG"
  stack_top="$(printf '%s' "$OUT" | grep -E '^  [0-9.]+%  .*alloc_big$' | head -1 \
               | sed -E 's/^  ([0-9.]+)%.*/\1/')"
  folded="$(ls "$F_BIG"/alloc-*.folded 2>/dev/null | head -1)"
  jsonf="$(ls "$F_BIG"/alloc-*.json 2>/dev/null | head -1)"
  pos_ok=1
  [ "$RC" = 0 ] || pos_ok=0
  printf '%s' "$OUT" | grep -qE '^sampling 256\.0 KiB bands for 0\.500s …$' || pos_ok=0
  printf '%s' "$OUT" | grep -qE '^files: .*alloc-[0-9]+\.json \([1-9]' || pos_ok=0
  printf '%s' "$OUT" | grep -qE '^files: .*alloc-[0-9]+\.folded \([1-9]' || pos_ok=0
  printf '%s' "$OUT" | grep -qE '^top stacks by bytes:$' || pos_ok=0
  [ -n "$stack_top" ] && ge "$stack_top" 50 || pos_ok=0
  printf '%s' "$OUT" | grep -qF "没有样本" && pos_ok=0
  [ -s "$folded" ] || pos_ok=0
  [ -s "$jsonf" ] || pos_ok=0
  grep -q ';alloc_big' "$folded" 2>/dev/null || pos_ok=0

  # 原始回包那一半：top.alloc[0].stack 就是那条（档位级的）栈。
  send_cmd allocbig 'big 200'
  wait_log allocbig 'BIG 200' 2 || true
  F_BIG2="$WORK/s627-big2"
  attach_run "$SOCK_A" --json flame alloc 0.5s --out "$F_BIG2"
  top_stack="$(printf '%s' "$OUT" | grep -oE '"alloc":\[\{"bytes":[0-9]+,"pct":[0-9.]+,"stack":"[^"]*"' | head -1)"
  jpos_ok=1
  [ "$RC" = 0 ] || jpos_ok=0
  printf '%s' "$OUT" | grep -qF '"top":{"alloc":[{' || jpos_ok=0
  case "$top_stack" in *alloc_big*) : ;; *) jpos_ok=0 ;; esac

  if [ "$pos_ok" = 1 ] && [ "$jpos_ok" = 1 ]; then
    ok s6-27-flame-alloc-256k-bands
  else
    bad s6-27-flame-alloc-256k-bands "pos=$pos_ok json=$jpos_ok top=[$stack_top] stack=[$top_stack] out=[$(printf '%s' "$OUT" | head -4 | tr '\n' '|')]"
  fi

  # 反例：4 KiB 一轮就丢 ⇒ 活集 ≲4 KiB、gc_trigger ≈ 8 KiB ⇒ 永远跨不过 256 KiB
  # 那一档。必须另起一个干净进程：上一段 `big 200` 攒下的 200 MiB 还攥在旧 actor
  # 手里（活集），同一进程里再采照样有样本（实测 218 MiB，栈仍是 alloc_big）。
  S_SMALL="$WORK/as.sock"
  F_SMALL="$WORK/s627-small"
  if ! start_fixture allocsm "$S_SMALL" "$TAVM" -q "$FIXTURE" allocbig "$S_SMALL"; then
    bad s6-27-flame-alloc-small-empty "allocbig (small) fixture did not start"
  else
  send_cmd allocsm 'small 4000'
  wait_log allocsm 'SMALL 4000' || true
  attach_run "$S_SMALL" flame alloc 0.5s --out "$F_SMALL"
  if [ "$RC" = 0 ] \
     && printf '%s' "$OUT" | grep -qE '^sampling 256\.0 KiB bands for 0\.500s …$' \
     && printf '%s' "$OUT" | grep -qF '没有样本' \
     && printf '%s' "$OUT" | grep -qF -- '--sample 4096' \
     && printf '%s' "$OUT" | grep -qE '^files: .*alloc-[0-9]+\.json \([1-9]'; then
    ok s6-27-flame-alloc-small-empty
  else
    bad s6-27-flame-alloc-small-empty "rc=$RC out=[$(printf '%s' "$OUT" | head -4 | tr '\n' '|')]"
  fi
  send_cmd allocsm stop
  fi
  send_cmd allocbig stop
fi

# ---------------------------------------------------------------- 判决

reports="$(sanitizer_reports "$LOG")"
if [ -z "$(grep -F "FAIL - " "$LOG")" ] && [ -z "$reports" ]; then
  grep -F "PASS - " "$LOG"
  npass="$(grep -cF "PASS - " "$LOG")"
  echo -e "${GREEN}✅ PASS${NC} (inspect-client: $npass cases: 3 call shapes + flame 谁开的谁关 + 流式 ps / 超时收尾 / --out 路径 + fake protocol + scenario 7 + §5.9 例 1–8 + §6-25/27)"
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