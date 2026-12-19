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
#     `ps` 的流式（峰值 RSS 门）、prof.start 收了却一直没武装时的收尾
#     （prof.stop）、`--out` 相对路径按客户端 cwd 解析；
#   - `--json` 信封：`ps` 的结果是真实的 {procs,truncated}（不是 null），
#     `id` 是这条命令的第一条请求；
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

# ---------------------------------------------------------------- 判决

reports="$(sanitizer_reports "$LOG")"
if [ -z "$(grep -F "FAIL - " "$LOG")" ] && [ -z "$reports" ]; then
  grep -F "PASS - " "$LOG"
  npass="$(grep -cF "PASS - " "$LOG")"
  echo -e "${GREEN}✅ PASS${NC} (inspect-client: $npass cases: 3 call shapes + flame 谁开的谁关 + 流式 ps / 超时收尾 / --out 路径 + fake protocol + scenario 7)"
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