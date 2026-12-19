#!/bin/bash
# test/run_1m_inspect.sh — 1M actor 规模下 inspect 的响应/开销门
# （docs/inspect-design.md §6 场景 8 / 19 / 26 / 28 / 31）。
#
# 为什么单独一个脚本：这五条场景只能在 1M actor 上量（~1.5 GB RSS、几十秒
# spawn），所以它是 **opt-in**：不进 `make test`、不进 CI，靠
# `make test-1m-inspect` 或 `bash test/run_1m_inspect.sh` 手动跑。
#
# 跑两趟 tavm（同一份夹具、同一条命令序列，唯一差别是分配采样开/关）：
#   趟 A（采样关）：场景 8（proc.list）/ 26（heap.stats）/ 19（RSS、名字表、
#                   Proc 字段数）
#   趟 B（采样开，§6-28 的 shift=18 = alloc_sample_bytes 262144）：
#                   场景 31（1M actor 活着时 prof.dump）/ 28（开/关的 spawn、
#                   稳态 CPU、RSS 数字；**只报数字、不设硬门**——并行机器噪声大）
# 每条时序跑 $TA_1M_REPEAT 次取中位数。
#
# 客户端**刻意**是 python3 的 AF_UNIX 行协议（$WORK/rpc.py，没有别的依赖）：
# 这里量的是服务端时序，不该掺进客户端自己的编译/镜像/CLI 开销。夹具开
# inspect 的 unix socket，计时在客户端量：从 connect() 前到把响应行读完
# （=「客户端看到答话」），判据的口径。-32000（忙拒）是协议里的正常回包，
# 重试并计数。真 TA 客户端（`tinyactor attach`）只在趟 B 当一条烟雾
# （ps --limit 10），不承担时间门。
#
# 环境变量：
#   TA_1M_N               worker 数，默认 1000000（缩小规模：200000，sanitizer 用）
#   TA_1M_STABLE_SECONDS  稳态观察窗口秒，默认 30（同 run_1m_actor.sh 的口径）
#   TA_1M_REPEAT          每条时序的重复次数，默认 5（取中位数；单次/3 次的首样本恒冷）
#   TA_1M_SPAWN_TIMEOUT   等 spawn 完的上限秒，默认 1800
#   TA_1M_KEEP=1          保留临时目录（现场排查）
#   TA_INSPECT_TAVM       换一个 tavm（树外 TSAN 副本用；默认 $PROJECT_DIR/tavm）
#   TA_1M_EXPECT_SAN=1    预期跑的是 sanitizer 副本：场景 26 的时间门降为 SKIP
#                         （锁插桩把 4×N 次锁操作放大约 10 倍），让「报告数 = 0」
#                         吃掉退出码 —— 有报告就 rc≠0，没报告就 rc=0
#
# 判据（逐字照 §6）：8/26 响应 <100 ms；31 dump ≤1 s；19/28 沿用 run_1m_actor.sh
# 的门（RSS <1536 MiB、稳态 CPU <3.0%）。场景 19 的「Proc 字段数不变」现场数
# ta.h 的 struct Proc 字段（上限 44 = base 8d5aff6 的数，sizeof 336）；场景 26 的
# 「分块持锁 ≤64 槽/次」现场查 ta.h 的 VM_PROC_SCAN_BATCH。
#
# 平台：本机是 macOS 时 run_1m_actor.sh 会直接 exit 2（它要 /proc）；这里不依赖
# /proc（RSS/CPU 走 ps），两边都能跑。Linux 上 ps 的 RSS 也是 KB，口径一致。
#
# 这些时间门是 **plain 构建（-O2）** 的门。sanitizer 副本要的是另一半：有 1M actor
# + 采样开着也不报一条竞争 —— 树外 `git archive HEAD` 一份、`make TSAN=1 all`，再
# `TA_INSPECT_TAVM=<副本>/tavm TA_1M_N=200000 TA_1M_EXPECT_SAN=1 bash
# test/run_1m_inspect.sh`：报告数必须是 0（B/sanitizer 门就在查这个），且
# `TA_1M_EXPECT_SAN=1` 把场景 26 的时间门降为 SKIP（锁插桩把 4×N 次锁操作
# 放大约 10 倍，那是插桩的代价，不是回归）—— 这样退出码就只代表「报告数 = 0」。
set -u

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
# shellcheck source=test/lib.sh
. "$SCRIPT_DIR/lib.sh"

TAVM="${TA_INSPECT_TAVM:-$PROJECT_DIR/tavm}"
N="${TA_1M_N:-1000000}"
STABLE_SECONDS="${TA_1M_STABLE_SECONDS:-30}"
REPEAT="${TA_1M_REPEAT:-5}"
SPAWN_TIMEOUT="${TA_1M_SPAWN_TIMEOUT:-1800}"
KEEP="${TA_1M_KEEP:-0}"

RESP_LIMIT_MS=100
DUMP_LIMIT_MS=1000
RSS_LIMIT_KB=$((1536 * 1024))
CPU_LIMIT=3.0
PROC_FIELDS_MAX=44  # base 8d5aff6 的 struct Proc 字段数
SCAN_BATCH_MAX=64   # §6-26：分块持锁 ≤64 槽/次
SAMPLE_BYTES=262144 # §6-28：shift=18
EXPECT_SAN="${TA_1M_EXPECT_SAN:-0}" # 1 = 跑的是 sanitizer 副本（场景 26 时间门降为 SKIP）
CLIENT_IMG="$PROJECT_DIR/tools/inspect_client.tabc"

SKIPPED=0
RPC_OUT=""
MEDIAN_MS=""
PER_RUN=""
LAST_RPC=""
VM_PID=""

# --------------------------------------------------------------------------
# 临时工作区：夹具、字节码、socket、FIFO、日志、prof.dump 输出全在里面
# （仓库里不留任何东西）。
# --------------------------------------------------------------------------
WORK="$(mktemp -d "${TMPDIR:-/tmp}/ta-1m-inspect.XXXXXX")"
SOCK="$WORK/s.sock"
# AF_UNIX 的 sun_path 上限 ~104 字节（macOS）：TMPDIR 很长时退到 /tmp。
if [ "${#SOCK}" -gt 95 ]; then
    SOCK="/tmp/ta-1m-inspect-$$.sock"
fi
FIFO="$WORK/cmd.fifo"
LOG="$WORK/vm.log"
PROF_DIR="$WORK/prof"

cleanup() {
    stop_vm
    if [ "$KEEP" = 1 ]; then
        echo "临时目录保留: $WORK"
    else
        rm -rf "$WORK"
    fi
    rm -f "$SOCK"
}
trap cleanup EXIT INT TERM

for tool in python3; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "run_1m_inspect: 需要 ${tool}（JSON-RPC 客户端用它，只有标准库）" >&2
        exit 2
    fi
done
if [ ! -x "$TAVM" ]; then
    echo "run_1m_inspect: 没有 $TAVM —— 先跑 make all（或设 TA_INSPECT_TAVM）" >&2
    exit 2
fi
mkdir -p "$PROF_DIR"

# --------------------------------------------------------------------------
# 客户端：最小 JSON-RPC 行协议（一行一条，socket.AF_UNIX）。
# 打 KEY=VALUE 行：elapsed_ms / attempts / 请求的字段路径。
# --------------------------------------------------------------------------
cat >"$WORK/rpc.py" <<'PY'
#!/usr/bin/env python3
"""inspect JSON-RPC 行协议的最小客户端（test/run_1m_inspect.sh 生成）。

用法: rpc.py call <sock> <method> <params-json> [<字段路径> ...]

打 KEY=VALUE 行（一行一条）：
    elapsed_ms=...   connect() 前到读完响应行的墙钟毫秒（含连接建立）——
                     「客户端看到答话」的口径，§6 的判据就是这么量的。
    attempts=...     重试次数。-32000（忙拒）是协议里的正常回包：服务线程
                     一次只服务一个连接，上一个刚 close 时可能撞上。
    <字段路径>=...   按点号走 JSON（如 result.next_offset；.length 取数组
                     长度）；缺键打 <missing>。

退出码：拿到一条正常 JSON 回包 = 0；连不上/超时/重试用尽/回的是 error = 2。
"""
import json
import socket
import sys
import time


def one_call(sock_path, payload, timeout):
    """一次连接 + 一条请求：返回 (elapsed_ms, raw_line_or_None, note)。"""
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    buf = b""
    t0 = time.perf_counter()
    try:
        s.connect(sock_path)
        s.sendall(payload)
        while b"\n" not in buf:
            chunk = s.recv(65536)
            if not chunk:
                break
            buf += chunk
    except OSError as e:
        return (time.perf_counter() - t0) * 1000.0, None, "io-error:%s" % e
    finally:
        s.close()
    dt = (time.perf_counter() - t0) * 1000.0
    line = buf.split(b"\n", 1)[0].strip()
    if not line:
        return dt, None, "no-response"
    return dt, line.decode("utf-8", "replace"), None


def dig(obj, path):
    cur = obj
    for part in path.split("."):
        if part == "length":
            if isinstance(cur, (list, dict, str)):
                return len(cur)
            return None
        if isinstance(cur, dict):
            if part not in cur:
                return "<missing>"
            cur = cur[part]
        elif isinstance(cur, list) and part.isdigit():
            i = int(part)
            if i >= len(cur):
                return "<missing>"
            cur = cur[i]
        else:
            return "<missing>"
    if cur is None:
        return "null"
    if cur is True:
        return "true"
    if cur is False:
        return "false"
    if isinstance(cur, float):
        return "%.3f" % cur
    if isinstance(cur, (dict, list)):
        return json.dumps(cur, separators=(",", ":"))
    return str(cur)


def main(argv):
    if len(argv) < 5 or argv[1] != "call":
        sys.stderr.write("usage: rpc.py call <sock> <method> <params-json> [fields...]\n")
        return 2
    sock_path, method, params_json = argv[2], argv[3], argv[4]
    fields = argv[5:]
    try:
        params = json.loads(params_json)
    except ValueError as e:
        sys.stderr.write("rpc: bad params json: %s\n" % e)
        return 2
    payload = (json.dumps({"jsonrpc": "2.0", "id": 1, "method": method, "params": params},
                          separators=(",", ":")) + "\n").encode()
    timeout = 600.0  # 服务端最慢的命令（prof.dump）也是秒级；这里只是挂死兜底
    note = None
    attempts = 0
    while attempts <= 20:
        dt, line, note = one_call(sock_path, payload, timeout)
        if line is None:
            time.sleep(0.05)
            attempts += 1
            continue
        try:
            resp = json.loads(line)
        except ValueError as e:
            note = "bad-json:%s" % e
            attempts += 1
            time.sleep(0.05)
            continue
        err = resp.get("error")
        if isinstance(err, dict) and err.get("code") == -32000:
            attempts += 1
            time.sleep(0.05)
            continue
        print("elapsed_ms=%.3f" % dt)
        print("attempts=%d" % attempts)
        for f in fields:
            print("%s=%s" % (f, dig(resp, f)))
        if isinstance(err, dict):
            print("error=%s" % err.get("message", ""))
            return 2
        return 0
    print("elapsed_ms=%.3f" % dt)
    print("attempts=%d" % attempts)
    print("error=%s" % (note or "retries-exhausted"))
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
PY

# --------------------------------------------------------------------------
# 夹具（生成到 ${WORK}，不入库）：spawn 形状照 test/actor/million-actors-ready.ta，
# 区别是先起 inspect 的 unix socket 并留一条 stdin 命令循环：
#   go     → 起 @N@ 个 worker（各自 recv()），报出这段墙钟耗时（毫秒）
#   churn  → 起 2 个只分配的小 actor，专门去抢采样的 ps->lock（场景 31）
#   exit   → 走正常收场（服务线程被 join）
# --------------------------------------------------------------------------
cat >"$WORK/prog.ta" <<'TA'
// 1M actor inspect 夹具（test/run_1m_inspect.sh 生成，不入库）。
import "tinyactor:lib/inspect"
import "tinyactor:lib/os"
import "tinyactor:lib/str"
import "tinyactor:lib/time"

fn worker() {
  recv()
}

fn spawn_workers(n) {
  if n <= 0 {
    0
  } else {
    let _ = spawn(fn { worker() })
    spawn_workers(n - 1)
  }
}

// go：起 @N@ 个 worker；量的是 spawn 这段墙钟（单调钟，毫秒），然后这个
// spawner 自己也停在 recv() 里（与基准同形：spawn 完就静）。
fn do_spawn() {
  let t0 = time.monotonic_ms()
  let _ = spawn_workers(@N@)
  let t1 = time.monotonic_ms()
  print("SPAWN_MS=" <> str.from_int(t1 - t0))
  recv()
}

// churn：两个只会分配的小 actor，专门去抢采样的 ps->lock（场景 31）。
// 常驻活集 keep 把 gc_trigger 抬到 2×活集（gc.c:250）——§7-25 的前提是
// 「每个 GC epoch 的分配量 > 2^18」：活集太小的时候 gc_trigger 只有 4 KiB
// （gc.c:252），heap_ptr 永远跨不过一个 256 KiB 的档，一个样本都不出。
// 每轮把 acc 长到 16000 再丢掉（keep 一直活着）。
fn mklist(n, acc) {
  if n <= 0 { acc } else { mklist(n - 1, cons(n, acc)) }
}

fn churn(keep, n, acc) {
  if n <= 0 {
    churn(keep, 16000, nil)
  } else {
    churn(keep, n - 1, cons(n, acc))
  }
}

fn read_line(acc) {
  match os.stdin_read(64) {
    s when string?(s) -> {
      let next = acc <> s
      if str.index_of(next, "\n") >= 0 { next } else { read_line(next) }
    }
    'eof -> acc
    _ -> read_line(acc)
  }
}

fn cmd_loop() {
  let cmd = str.trim(read_line(""))
  if cmd == "go" {
    let _ = spawn(fn { do_spawn() })
    print("GO")
    cmd_loop()
  } else if cmd == "churn" {
    let _ = spawn(fn { churn(mklist(8000, nil), 16000, nil) })
    let _ = spawn(fn { churn(mklist(8000, nil), 16000, nil) })
    print("CHURNING")
    cmd_loop()
  } else if cmd == "exit" || cmd == "" {
    0
  } else {
    cmd_loop()
  }
}

fn main() {
  let _ = inspect.serve_unix("@SOCK@")
  print("READY")
  cmd_loop()
}
TA
sed -e "s|@N@|$N|g" -e "s|@SOCK@|$SOCK|g" "$WORK/prog.ta" >"$WORK/prog.gen.ta" &&
    mv "$WORK/prog.gen.ta" "$WORK/prog.ta"

# --------------------------------------------------------------------------
# 小工具
# --------------------------------------------------------------------------

# wait_log <ERE> <秒>：等 $LOG 出现匹配行（0.1s 粒度；进程死了立刻返回）
wait_log() {
    local pat="$1" budget="$2" ticks=0 max
    max=$((budget * 10))
    while [ "$ticks" -lt "$max" ]; do
        grep -qE "$pat" "$LOG" && return 0
        kill -0 "$VM_PID" 2>/dev/null || { grep -qE "$pat" "$LOG"; return $?; }
        sleep 0.1
        ticks=$((ticks + 1))
    done
    return 1
}

# log_value <KEY=ERE>：取日志里那行的值（例：SPAWN_MS=1234 → 1234）
log_value() {
    grep -m1 -E "^$1" "$LOG" | sed 's/^[^=]*=//'
}

send_cmd() { printf '%s\n' "$1" >&3; }

# rpc <method> <params-json> [字段...] → RPC_OUT（KEY=VALUE 行）；0 = 拿到回包
rpc() {
    local method="$1" params="$2"
    shift 2
    RPC_OUT="$(python3 "$WORK/rpc.py" call "$SOCK" "$method" "$params" "$@" 2>&1)"
    return $?
}

# rpc_field <KEY=VALUE 文本> <key>
rpc_field() {
    printf '%s\n' "$1" | awk -F= -v k="$2" '$1 == k { sub(/^[^=]*=/, ""); print; exit }'
}

# measure <method> <params-json> [字段...]：跑 $REPEAT 次，中位数进 MEDIAN_MS，
# 各次进 PER_RUN，最后一轮的回包留在 LAST_RPC。
measure() {
    local method="$1" params="$2"
    shift 2
    local i one times=""
    MEDIAN_MS=""
    PER_RUN=""
    for i in $(seq 1 "$REPEAT"); do
        if ! rpc "$method" "$params" "$@"; then
            LAST_RPC="$RPC_OUT"
            return 1
        fi
        LAST_RPC="$RPC_OUT"
        one="$(rpc_field "$RPC_OUT" elapsed_ms)"
        times="$times $one"
    done
    PER_RUN="$(printf '%s\n' $times | tr '\n' ' ' | sed 's/ *$//')"
    MEDIAN_MS="$(printf '%s\n' $times | sort -n | awk '{ a[NR] = $1 } END { print a[int((NR + 1) / 2)] }')"
    return 0
}

# lt <a> <b>：a < b（浮点）
lt() { awk -v a="$1" -v b="$2" 'BEGIN { exit !(a < b) }'; }

# cpu_secs <pid>：该进程累计 CPU 秒（ps 的 cputime，10 ms 分辨率）
cpu_secs() {
    ps -o cputime= -p "$1" 2>/dev/null | awk '
        { n = split($1, p, /[-:]/)
          if (n == 4) { v = p[1] * 86400 + p[2] * 3600 + p[3] * 60 + p[4] }
          else { v = 0; for (i = 1; i <= n; i++) v = v * 60 + p[i] }
          printf "%.2f\n", v }'
}

# rss_kb <pid>：当前 RSS（KB）
rss_kb() { ps -o rss= -p "$1" 2>/dev/null | tr -d ' '; }

load_avg() { uptime | sed -n 's/.*load averages*: *//p'; }

# steady_window <标签>：量 STABLE_SECONDS 秒的稳态 CPU% 与 RSS（口径同
# run_1m_actor.sh：CPU 用窗口两端的累计 CPU 差，RSS 取窗口末尾）。
# 结果 → STEADY_CPU / STEADY_RSS_KB（全局）。
steady_window() {
    local label="$1" c0 c1 t0 t1 elapsed
    STEADY_CPU=""
    STEADY_RSS_KB=""
    if [ "$STABLE_SECONDS" -le 0 ]; then
        STEADY_RSS_KB="$(rss_kb "$VM_PID")"
        echo "  [$label] 跳过稳态窗口（TA_1M_STABLE_SECONDS=0）；当前 RSS ${STEADY_RSS_KB} KB"
        return 0
    fi
    c0="$(cpu_secs "$VM_PID")"
    t0="$(date +%s)"
    sleep "$STABLE_SECONDS"
    STEADY_RSS_KB="$(rss_kb "$VM_PID")"
    c1="$(cpu_secs "$VM_PID")"
    t1="$(date +%s)"
    elapsed=$((t1 - t0))
    [ "$elapsed" -gt 0 ] || elapsed=1
    STEADY_CPU="$(awk -v a="$c0" -v b="$c1" -v s="$elapsed" 'BEGIN { printf "%.2f", (b - a) * 100 / s }')"
    echo "  [$label] 稳态 ${elapsed}s: CPU ${STEADY_CPU}%（门 <${CPU_LIMIT}%）, RSS ${STEADY_RSS_KB} KB（门 <${RSS_LIMIT_KB} KB）, load $(load_avg)"
}

scene_pass() {
    TOTAL=$((TOTAL + 1))
    PASSED=$((PASSED + 1))
    echo -e "  ${GREEN}PASS${NC} - 场景 $1: $2"
}
scene_fail() {
    TOTAL=$((TOTAL + 1))
    FAILED=$((FAILED + 1))
    FAILED_TESTS+=("场景 $1: $2")
    echo -e "  ${RED}FAIL${NC} - 场景 $1: $2"
}
scene_skip() {
    SKIPPED=$((SKIPPED + 1))
    echo -e "  ${YELLOW}SKIP${NC} - 场景 $1: $2"
}

start_vm() {
    : >"$LOG"
    rm -f "$SOCK" "$FIFO"
    mkfifo "$FIFO"
    exec 3<>"$FIFO" # 读写打开：没有写端时读端也看不到 EOF
    "$TAVM" -q "$WORK/prog.tabc" <"$FIFO" >>"$LOG" 2>&1 &
    VM_PID=$!
    if ! wait_log '^READY$' 180; then
        echo "  tavm 没等到 READY（tavm=${TAVM}）" >&2
        tail -5 "$LOG" | sed 's/^/    | /' >&2
        return 1
    fi
    return 0
}

# stop_vm：先走正常收场（发 exit，场景 18 的 join 路径），再退化到 TERM/KILL。
# 结果 → VM_EXIT_CODE / VM_STOPPED_CLEAN（1 = exit 后 10s 内自己退出且退出码 0）。
VM_EXIT_CODE=""
VM_STOPPED_CLEAN=0
stop_vm() {
    [ -n "$VM_PID" ] || return 0
    VM_EXIT_CODE=""
    VM_STOPPED_CLEAN=0
    if kill -0 "$VM_PID" 2>/dev/null; then
        printf 'exit\n' >&3 2>/dev/null || true
        local ticks=0
        while kill -0 "$VM_PID" 2>/dev/null && [ "$ticks" -lt 100 ]; do
            sleep 0.1
            ticks=$((ticks + 1))
        done
        if kill -0 "$VM_PID" 2>/dev/null; then
            kill -TERM "$VM_PID" 2>/dev/null || true
            ticks=0
            while kill -0 "$VM_PID" 2>/dev/null && [ "$ticks" -lt 100 ]; do
                sleep 0.1
                ticks=$((ticks + 1))
            done
        fi
        if kill -0 "$VM_PID" 2>/dev/null; then
            kill -KILL "$VM_PID" 2>/dev/null || true
        fi
    fi
    wait "$VM_PID" 2>/dev/null
    VM_EXIT_CODE=$?
    [ "$VM_EXIT_CODE" -eq 0 ] && VM_STOPPED_CLEAN=1
    VM_PID=""
    exec 3>&- 2>/dev/null || true
    rm -f "$SOCK"
    return 0
}

# 两趟之间要比的数字
OFF_SPAWN_MS=""
OFF_CPU=""
OFF_RSS_KB=""
ON_SPAWN_MS=""
ON_CPU=""
ON_RSS_KB=""

# --------------------------------------------------------------------------
# 趟 A（采样关）：场景 8 / 19 / 26
# --------------------------------------------------------------------------
run_off() {
    echo "${BLUE}== 趟 A：分配采样关（场景 8 / 19 / 26）${NC}"
    if ! start_vm; then
        scene_fail "A/起进程" "tavm 起不来或没到 READY"
        return 1
    fi
    if ! rpc describe '{}' result.protocol result.methods.length result.workers; then
        scene_fail "A/describe" "describe 没回包（${RPC_OUT}）"
        stop_vm
        return 1
    fi
    local proto
    proto="$(rpc_field "$RPC_OUT" result.protocol)"
    echo "  describe: protocol=$proto methods=$(rpc_field "$RPC_OUT" result.methods.length) workers=$(rpc_field "$RPC_OUT" result.workers)"
    if [ "$proto" != 1 ]; then
        scene_fail "A/describe" "protocol=$proto != 1"
        stop_vm
        return 1
    fi

    # --- spawn N 个 worker（与基准同形）---
    send_cmd go
    # spawn 进行中插一次 proc.list：此刻调度器在忙，最考「服务线程不与调度器
    # 抢锁到卡死」。只报数字，不设门（§6-8 的判据是 1M 都 parked 之后）。
    sleep 1
    if ! grep -q '^SPAWN_MS=' "$LOG"; then
        if rpc proc.list '{"limit":10}' result.next_offset; then
            echo "  mid-spawn proc.list limit=10: $(rpc_field "$RPC_OUT" elapsed_ms) ms（spawn 还在跑，不算门）"
        else
            echo "  mid-spawn proc.list 无回包: $RPC_OUT"
        fi
    fi
    if ! wait_log '^SPAWN_MS=' "$SPAWN_TIMEOUT"; then
        scene_fail "A/spawn" "等 SPAWN_MS 超时（${SPAWN_TIMEOUT}s）"
        stop_vm
        return 1
    fi
    OFF_SPAWN_MS="$(log_value 'SPAWN_MS=')"
    echo "  spawn ${N} workers: ${OFF_SPAWN_MS} ms"

    # --- 稳态窗口：RSS / CPU（场景 19 的门，口径同 run_1m_actor.sh）---
    steady_window "A"
    OFF_CPU="$STEADY_CPU"
    OFF_RSS_KB="$STEADY_RSS_KB"

    # --- 场景 8：proc.list limit=10（中位数 <100 ms，next_offset 非 null）---
    if measure proc.list '{"limit":10}' result.next_offset result.truncated result.procs.length result.procs.0.state; then
        local next trunc cnt n2 detail
        next="$(rpc_field "$LAST_RPC" result.next_offset)"
        trunc="$(rpc_field "$LAST_RPC" result.truncated)"
        cnt="$(rpc_field "$LAST_RPC" result.procs.length)"
        detail="limit=10 中位数 ${MEDIAN_MS} ms（${REPEAT} 次: ${PER_RUN}）, len=$cnt, next_offset=$next, truncated=$trunc, procs[0].state=$(rpc_field "$LAST_RPC" result.procs.0.state)"
        # 翻一页：next_offset 得往前走（分页确实在推），不是原地不动。
        if rpc proc.list "{\"offset\":$next,\"limit\":10}" result.next_offset; then
            n2="$(rpc_field "$RPC_OUT" result.next_offset)"
            detail="${detail}；offset=$next 的下一页 next_offset=$n2"
            if lt "$MEDIAN_MS" "$RESP_LIMIT_MS" && [ "$next" != "null" ] && [ "$cnt" = 10 ] && [ "$n2" != "null" ] && [ "$n2" -gt "$next" ]; then
                scene_pass 8 "$detail"
            else
                scene_fail 8 "$detail"
            fi
        else
            scene_fail 8 "${detail}；翻第二页没回包: $RPC_OUT"
        fi
        # 一页最大 1000 行（§5.5 的页上限）的耗时：给报告当「每行成本」的锚。
        if measure proc.list '{"limit":1000}' result.procs.length; then
            echo "  proc.list limit=1000 中位数 ${MEDIAN_MS} ms（${PER_RUN}）"
        fi
    else
        scene_fail 8 "proc.list 没回包: $RPC_OUT"
    fi

    # --- 场景 26：heap.stats（中位数 <100 ms；分块持锁 ≤64 槽/次）---
    if measure heap.stats '{"top":10}' result.actors_total result.actors_measured result.arena_sum result.heap_used_sum result.mbox_bytes_total result.peak_rss_bytes result.top.length; then
        local total measured arena used mbox peak rss_ps detail batch
        total="$(rpc_field "$LAST_RPC" result.actors_total)"
        measured="$(rpc_field "$LAST_RPC" result.actors_measured)"
        arena="$(rpc_field "$LAST_RPC" result.arena_sum)"
        used="$(rpc_field "$LAST_RPC" result.heap_used_sum)"
        mbox="$(rpc_field "$LAST_RPC" result.mbox_bytes_total)"
        peak="$(rpc_field "$LAST_RPC" result.peak_rss_bytes)"
        rss_ps="$(rss_kb "$VM_PID")"
        # 分块持锁的静态证据：ta.h 的 VM_PROC_SCAN_BATCH（api.c 的 vm_proc_scan
        # 一批就是它在一次 procs_lock 里）。
        batch="$(awk '/^#define VM_PROC_SCAN_BATCH / { print $3; exit }' "$PROJECT_DIR/ta.h")"
        detail="中位数 ${MEDIAN_MS} ms（${REPEAT} 次: ${PER_RUN}）, actors_total=$total, actors_measured=$measured, arena_sum=$arena, heap_used_sum=$used, mbox_bytes_total=$mbox, peak_rss_bytes=${peak}（ps RSS ${rss_ps} KB）, top=$(rpc_field "$LAST_RPC" result.top.length), VM_PROC_SCAN_BATCH=${batch:-?}"
        if [ "$EXPECT_SAN" = 1 ]; then
            # sanitizer 副本：时间门降为 SKIP（锁插桩的代价），结构判据照旧。
            if [ -n "$batch" ] && [ "$batch" -le "$SCAN_BATCH_MAX" ] &&
                [ "$total" -ge "$N" ] && [ "$measured" -gt 0 ]; then
                scene_skip 26 "${detail}（TA_1M_EXPECT_SAN=1：时间门在 sanitizer 下不算数，判据是报告数 = 0）"
            else
                scene_fail 26 "$detail"
            fi
        elif lt "$MEDIAN_MS" "$RESP_LIMIT_MS" && [ -n "$batch" ] && [ "$batch" -le "$SCAN_BATCH_MAX" ] &&
            [ "$total" -ge "$N" ] && [ "$measured" -gt 0 ]; then
            scene_pass 26 "$detail"
        else
            scene_fail 26 "$detail"
        fi
        # peak_rss_bytes 与 ps 的 RSS 同量级（差 2 倍以内；单位都是字节/KB）。
        if [ "$peak" != "null" ] && [ "$rss_ps" -gt 0 ]; then
            local ratio
            ratio="$(awk -v a="$peak" -v b="$((rss_ps * 1024))" 'BEGIN { printf "%.2f", a / b }')"
            echo "  peak_rss_bytes / ps RSS = ${ratio}（同量级 = 0.5..2.0）"
        fi
    else
        scene_fail 26 "heap.stats 没回包: $RPC_OUT"
    fi

    # --- 场景 19：不命名时名字表 ~0 字节；Proc 字段数不变；RSS 门照过 ---
    local names="?" fields detail
    if rpc proc.list '{"limit":1000}' result.procs.length result.procs; then
        names="$(rpc_field "$RPC_OUT" result.procs | python3 -c 'import json, sys
a = json.load(sys.stdin)
print(sum(1 for p in a if p.get("name") is not None))')"
    fi
    # struct Proc 的字段数（去注释后按 ; 数声明）：base 8d5aff6 是 44。
    fields="$(python3 - "$PROJECT_DIR/ta.h" <<'PY'
import re, sys
src = open(sys.argv[1]).read()
m = re.search(r'\nstruct Proc \{(.*?)\n\};', src, re.S)
body = m.group(1) if m else ""
body = re.sub(r'/\*.*?\*/', ' ', body, flags=re.S)
body = re.sub(r'//[^\n]*', ' ', body)
print(len([d for d in body.split(';') if d.strip()]))
PY
)"
    detail="名字非 null 的采样行=$names/1000, struct Proc 字段数=${fields}（上限 $PROC_FIELDS_MAX = base 8d5aff6）, RSS=${OFF_RSS_KB} KB（门 <${RSS_LIMIT_KB}）, 稳态 CPU=${OFF_CPU}%（门 <${CPU_LIMIT}%）"
    if [ "$names" = 0 ] && [ "$fields" -le "$PROC_FIELDS_MAX" ] && [ -n "$OFF_RSS_KB" ] && [ "$OFF_RSS_KB" -lt "$RSS_LIMIT_KB" ] && lt "${OFF_CPU:-99}" "$CPU_LIMIT"; then
        scene_pass 19 "$detail"
    else
        scene_fail 19 "$detail"
    fi

    stop_vm
    if [ "$VM_STOPPED_CLEAN" = 1 ]; then
        echo "  A 收场: exit 后正常退出（退出码 0）"
    else
        scene_fail "A/收场" "exit 没在 10s 内退出或退出码=${VM_EXIT_CODE}（场景 18 的 join 路径）"
    fi
    local reports
    reports="$(sanitizer_reports "$LOG")"
    if [ -n "$reports" ]; then
        scene_fail "A/sanitizer" "tavm 日志里有 sanitizer 报告"
        echo "$reports" | sed 's/^/    | /'
    fi
    return 0
}

# --------------------------------------------------------------------------
# 趟 B（采样开）：场景 31 / 28
# --------------------------------------------------------------------------
run_on() {
    echo "${BLUE}== 趟 B：分配采样开（shift=18，场景 31 / 28）${NC}"
    if ! start_vm; then
        scene_fail "B/起进程" "tavm 起不来或没到 READY"
        return 1
    fi

    # prof.start 是 fire-and-forget：回包 ≠ 已武装，真状态看 prof.status。
    if ! rpc prof.start "{\"kinds\":[\"alloc\"],\"dir\":\"$PROF_DIR\",\"alloc_sample_bytes\":$SAMPLE_BYTES}" result.armed result.alloc_sample_bytes; then
        scene_fail "B/prof.start" "prof.start 没回包: $RPC_OUT"
        stop_vm
        return 1
    fi
    local armed=0 i=0
    while [ "$i" -lt 50 ]; do
        if rpc prof.status '{}' result.alloc_armed result.alloc_sample_bytes result.cpu_armed result.has_state; then
            if [ "$(rpc_field "$RPC_OUT" result.alloc_armed)" = "true" ] &&
                [ "$(rpc_field "$RPC_OUT" result.alloc_sample_bytes)" = "$SAMPLE_BYTES" ]; then
                armed=1
                break
            fi
        fi
        sleep 0.1
        i=$((i + 1))
    done
    if [ "$armed" != 1 ]; then
        scene_fail "B/prof.start" "5s 内没武装上: $RPC_OUT"
        stop_vm
        return 1
    fi
    echo "  prof.start: alloc_armed=true, alloc_sample_bytes=${SAMPLE_BYTES}（shift=18）, cpu_armed=$(rpc_field "$RPC_OUT" result.cpu_armed)"

    # --- 同趟 A 的 spawn + 稳态窗口（场景 28 的对照数字）---
    send_cmd go
    sleep 1
    if ! grep -q '^SPAWN_MS=' "$LOG"; then
        if rpc proc.list '{"limit":10}' result.next_offset; then
            echo "  mid-spawn proc.list limit=10: $(rpc_field "$RPC_OUT" elapsed_ms) ms（spawn 还在跑，不算门）"
        fi
    fi
    if ! wait_log '^SPAWN_MS=' "$SPAWN_TIMEOUT"; then
        scene_fail "B/spawn" "等 SPAWN_MS 超时（${SPAWN_TIMEOUT}s）"
        stop_vm
        return 1
    fi
    ON_SPAWN_MS="$(log_value 'SPAWN_MS=')"
    echo "  spawn ${N} workers（采样开）: ${ON_SPAWN_MS} ms"

    steady_window "B"
    ON_CPU="$STEADY_CPU"
    ON_RSS_KB="$STEADY_RSS_KB"

    # --- TA 客户端烟雾：真 `tinyactor attach` 打这条 1M 的 socket（<100 ms 口径）---
    # 只跑 limit=10：全量流式 ps 在 1M 上是 ~150 s（lib/json 的 try_parse 是
    # O(n²)，已知问题，另记），不当门也不在 1M 上跑。镜像先备好：attach 首次
    # 会现场编（~2 s），编译不能算进 <100 ms 的门；编译走仓库树的 tinyactor
    # （客户端不带 sanitizer，与 TA_INSPECT_TAVM 指的树外副本无关）。
    if [ ! -s "$CLIENT_IMG" ] || [ "$PROJECT_DIR/tools/inspect_client.ta" -nt "$CLIENT_IMG" ]; then
        (cd "$PROJECT_DIR" && ./tinyactor build tools/inspect_client.ta tools/inspect_client.tabc) \
            >"$WORK/client-build.log" 2>&1 ||
            scene_fail "B/client-build" "客户端镜像编译失败（$WORK/client-build.log）"
    fi
    local smoke_rc smoke_ms smoke_lines smoke_detail
    smoke_ms="$(python3 - "$SOCK" "$PROJECT_DIR/tinyactor" "$WORK/ps_smoke.out" <<'PY'
import subprocess, sys, time
sock, cli, out = sys.argv[1], sys.argv[2], sys.argv[3]
t0 = time.perf_counter()
with open(out, "w") as f:
    rc = subprocess.call([cli, "attach", sock, "ps", "--limit", "10"],
                         stdout=f, stderr=subprocess.STDOUT)
print("%d %.0f" % (rc, (time.perf_counter() - t0) * 1000.0))
PY
)"
    smoke_rc="${smoke_ms%% *}"
    smoke_ms="${smoke_ms##* }"
    smoke_lines="$(wc -l <"$WORK/ps_smoke.out" | tr -d ' ')"
    smoke_detail="tinyactor attach ps --limit 10: ${smoke_ms} ms（门 <${RESP_LIMIT_MS} ms）, rc=${smoke_rc}, 输出 ${smoke_lines} 行"
    if [ "$smoke_rc" = 0 ] && lt "$smoke_ms" "$RESP_LIMIT_MS" && [ "$smoke_lines" -ge 11 ] &&
        grep -qF "! truncated: true" "$WORK/ps_smoke.out"; then
        scene_pass "B/attach" "$smoke_detail"
    else
        scene_fail "B/attach" "$smoke_detail（rc=0 / <${RESP_LIMIT_MS} ms / ≥11 行 / 含 \`! truncated: true\` 四条全要过；输出在 $WORK/ps_smoke.out）"
    fi

    # --- 场景 31：1M actor 活着时 prof.dump ≤1 s；dump 完 ps/prof.status 立即答 ---
    send_cmd churn
    if ! wait_log '^CHURNING$' 30; then
        scene_fail 31 "churn 没起来（夹具的 churn 命令没应答）"
        stop_vm
        return 1
    fi
    sleep 1 # 让 churn 攒出样本（ps->lock 上真的有人在抢）

    if measure prof.dump '{}' result.files.length result.files.0 result.files.1 result.top.alloc.0.stack result.top.alloc.0.bytes; then
        local files_detail f0 f1 fok=1 detail
        f0="$(rpc_field "$LAST_RPC" result.files.0)"
        f1="$(rpc_field "$LAST_RPC" result.files.1)"
        for f in "$f0" "$f1"; do
            [ -f "$f" ] || fok=0
        done
        files_detail="files=$(rpc_field "$LAST_RPC" result.files.length)（$f0, ${f1}；落盘=${fok}）, top.alloc[0]=$(rpc_field "$LAST_RPC" result.top.alloc.0.stack)/$(rpc_field "$LAST_RPC" result.top.alloc.0.bytes) B"
        detail="prof.dump 中位数 ${MEDIAN_MS} ms（${REPEAT} 次: ${PER_RUN}）, $files_detail"
        if lt "$MEDIAN_MS" "$DUMP_LIMIT_MS" && [ "$fok" = 1 ]; then
            scene_pass 31 "$detail"
        else
            scene_fail 31 "$detail"
        fi
    else
        scene_fail 31 "prof.dump 没回包: $RPC_OUT"
    fi

    # dump 一结束就紧跟着问：ps->lock 的窗口只到拷表为止（§7-23），所以这两条
    # 都应当是常态耗时，而不是等 dump 的写盘。
    if rpc prof.status '{}' result.alloc_armed result.has_state result.alloc_sample_bytes; then
        local ms detail
        ms="$(rpc_field "$RPC_OUT" elapsed_ms)"
        detail="dump 后立即 prof.status: ${ms} ms, alloc_armed=$(rpc_field "$RPC_OUT" result.alloc_armed), has_state=$(rpc_field "$RPC_OUT" result.has_state), alloc_sample_bytes=$(rpc_field "$RPC_OUT" result.alloc_sample_bytes)"
        if lt "$ms" "$RESP_LIMIT_MS" && [ "$(rpc_field "$RPC_OUT" result.alloc_armed)" = "true" ] &&
            [ "$(rpc_field "$RPC_OUT" result.has_state)" = "true" ]; then
            scene_pass "31/status" "$detail"
        else
            scene_fail "31/status" "$detail"
        fi
    else
        scene_fail "31/status" "prof.status 没回包: $RPC_OUT"
    fi
    if rpc proc.list '{"limit":10}' result.next_offset result.procs.length; then
        local ms detail
        ms="$(rpc_field "$RPC_OUT" elapsed_ms)"
        detail="dump 后立即 proc.list limit=10: ${ms} ms, next_offset=$(rpc_field "$RPC_OUT" result.next_offset), len=$(rpc_field "$RPC_OUT" result.procs.length)"
        if lt "$ms" "$RESP_LIMIT_MS"; then
            scene_pass "31/ps" "$detail"
        else
            scene_fail "31/ps" "$detail"
        fi
    else
        scene_fail "31/ps" "proc.list 没回包: $RPC_OUT"
    fi

    # --- 场景 28：开/关的对照数字（≤2% 只报数字，不设硬门）---
    if [ -n "$OFF_SPAWN_MS" ] && [ -n "$ON_SPAWN_MS" ]; then
        local dspawn dpct detail
        dspawn=$((ON_SPAWN_MS - OFF_SPAWN_MS))
        dpct="$(awk -v a="$OFF_SPAWN_MS" -v b="$ON_SPAWN_MS" 'BEGIN { printf "%+.2f", (b - a) * 100 / a }')"
        detail="spawn 关=${OFF_SPAWN_MS} ms / 开=${ON_SPAWN_MS} ms（${dpct}%，判据 ≤2%）；稳态 CPU 关=${OFF_CPU}%/开=${ON_CPU}%；RSS 关=${OFF_RSS_KB} KB/开=${ON_RSS_KB} KB。**不设硬门**（并行机器噪声；判据是 run_1m_actor.sh 的稳态 RSS/CPU，spawn 只是顺手报的）；关闭时 alloc_prof_bump 调用数为 0（唯一调用点在 ta_inline.h 的 if (ta_alloc_prof_on()) 里；alloc_prof_bump 入口另有 shift <= 0 早退）"
        scene_skip 28 "${detail}（Δspawn=$dspawn ms）"
    else
        scene_skip 28 "趟 A 没拿到 spawn 数字，无法对照"
    fi

    stop_vm
    if [ "$VM_STOPPED_CLEAN" = 1 ]; then
        echo "  B 收场: exit 后正常退出（退出码 0）"
    else
        scene_fail "B/收场" "exit 没在 10s 内退出或退出码=${VM_EXIT_CODE}（有 1M actor 活着时收场，不崩不挂）"
    fi
    local reports
    reports="$(sanitizer_reports "$LOG")"
    if [ -n "$reports" ]; then
        scene_fail "B/sanitizer" "tavm 日志里有 sanitizer 报告"
        echo "$reports" | sed 's/^/    | /'
    fi
    return 0
}

# --------------------------------------------------------------------------
# main
# --------------------------------------------------------------------------
echo "== 1M actor inspect 门：N=$N, 稳态窗口 ${STABLE_SECONDS}s, 每条测 $REPEAT 次 =="
echo "   tavm=$TAVM"
echo "   机器: $(uname -sm), load $(load_avg)"

# 夹具编译（vendor 链接建在临时目录里：tinyactor 按「第一个有 vendor/ 的祖先」
# 定项目根，所以 $WORK 里只要有一个 vendor/<树名> 指回本仓就够了）。
mkdir -p "$WORK/vendor"
ln -sfn "$PROJECT_DIR" "$WORK/vendor/tinyactor"
if ! (cd "$PROJECT_DIR" && ./tinyactor build "$WORK/prog.ta" "$WORK/prog.tabc" >"$WORK/build.log" 2>&1); then
    echo "run_1m_inspect: 夹具编译失败（$WORK/build.log）:" >&2
    cat "$WORK/build.log" >&2
    exit 2
fi
echo "   夹具编译完成（$WORK/prog.tabc）"

run_off || true
run_on || true

echo "   机器: $(uname -sm), load $(load_avg)"
print_summary
echo -e "${YELLOW}SKIP${NC}: $SKIPPED 条（场景 28 只报数字，不设硬门；TA_1M_EXPECT_SAN=1 时场景 26 的时间门也降为 SKIP）"
[ "$FAILED" -eq 0 ]