# 调试与观测 —— 现有能力怎么用

使用指南。机制层面的 why 在各自的 design note 里（[trace-design.md](trace-design.md)、
[oom-isolation-design.md](oom-isolation-design.md)、[coverage-design.md](coverage-design.md)、
[inspect-design.md](inspect-design.md)），
本文只回答「出了问题按什么顺序、拿什么命令查」。最后一节是对照 Go 的缺口清单。

## 0. 一张地图

| 你想知道 | 用什么 | 在哪看 |
|---|---|---|
| 崩在哪（原因 + TA 栈） | 默认开，什么都不用做 | stderr |
| 为什么 OOM、内存占在哪 | 同上（`'oom` 隔离） | stderr |
| 一次 `spawn`/`send` 拷贝多大、谁要的 | 同上，或 `TA_COPY_SKETCH=1` | stderr |
| **自己**此刻的栈 | `vm.backtrace()` | 你的 String |
| 时间花在哪些函数上 | `tavm --profile[=base]` | `<base>.folded` / `<base>.json` |
| 长跑进程此刻花在哪 | `kill -USR2` 或 `vm.prof_dump(path)` | 同上 |
| 谁 spawn/send/GC 了、各多久 | `trace.set_sink` + `trace.enable("sched"/"gc")` | `trace-*.bin` → `trace_decode` |
| 业务自己的分段/事件 | `trace.span` / `trace.emit` | 同上 + `trace-spans.bin` |
| 哪个 TA 函数没被跑到 | `tinyactor build --cov` / `make coverage-ta` | `.covmap` + dump → HTML |
| **谁在等什么**、某个 actor 此刻在干什么 | `tinyactor attach` → `ps` / `dump` / `where PID` | 终端（§4） |
| 内存涨在哪、谁在猛分配 | 同上 → `mem` / `mem PID --diff 5s` / `flame alloc` | 终端 + `alloc-*.json`（§4） |
| 已经 `'oom` 死过一个 actor（事后才来查） | 同上 → `oom` | 终端（§4） |

**排查顺序**：崩了先看 stderr（信息量最大，且不需要任何开关）；没崩但慢 → profiler；
没崩但内存涨 → trace 的 `gc` 事件；**活着但不崩不慢、想知道某个 actor 此刻在干什么 →
`tinyactor attach`**（§4，进程自己开一个 socket，从终端一条条问）。

## 1. 崩溃现场（默认开，零开关）

### 1.1 异常死亡：CRASH 报告

```console
$ ./tinyactor run test/crash/actor-crash.ta
** CRASH pid 1: 'divzero
   at crasher (fn 2)
main alive
```

两行：`'<原因符号>` + TA 栈（leaf→root，最多 64 帧，超长时按整帧截断并补一行 `   ...`）。
整份报告在栈缓冲里拼好后**一次** `write(2)` 落盘，多 worker 同时崩不会把行结构打烂
（`src/scheduler.c` 的 `crash_report_write`）。只有异常死亡（原因非 nil）才打，
正常返回静默。栈走的是和 profiler / `vm.backtrace()` 同一套 `vm_walk_stack`。

### 1.2 OOM：`'oom` 隔离 + 内存现场

arena 竭尽不再 abort 整个进程，而是当前 actor 以 `'oom` 死掉（其余 actor 照跑），
报告里除了栈还有一份内存现场：

```console
$ TA_ACTOR_HEAP=65536 ./tinyactor run test/crash/oom-with-mailbox.ta
tavm: actor heap arena exhausted (allocation does not fit: heap + stack exceed the arena) — pid 1: arena 64 KiB, heap 63 KiB, stack 120 B, mailbox 200 msgs / 206 KiB, need 24 B, cap 64 KiB. Raise TA_ACTOR_HEAP (bytes) to give each actor a bigger arena.
** CRASH pid 1: 'oom
   at eat (fn 3)
   at main>lambda#8>lambda#7>lambda#6 (fn 6)
tavm:   arena walk: 63.8 KiB in 2724 objects (heap since the last GC):
tavm:     pair       63.7 KiB     2722 objs  avg 24 B
tavm:     clos           24 B        1 objs  avg 24 B
tavm:     string         16 B        1 objs  avg 16 B
tavm:     largest: pair          24 B
```

怎么读第一行（它是全篇唯一的「四个数一起给」的地方）：

- `arena` = 块总大小，`cap` = `TA_ACTOR_HEAP` 上限，`heap` = 堆已用，`stack` = 栈已用；
- `mailbox N msgs / M KiB` = 这个 actor 还没收的消息占多少；
- `need` = 这次分配要多少字节。**`need` 接近或超过 `arena` → 单个对象太大**（看 `largest:`）；
  `mailbox` 占大头 → 消息积压；`heap` 占大头 → 看 `arena walk` 的按类型表。

`arena walk` 是**上次 GC 以来**的堆：按对象形状（pair / clos / string / …）归类，
`largest:` 给头部大小，字符串附前若干字节内容。注意 `largest: pair 24 B` 里的 24 B 是
pair **头**的大小，不代表它指向的子树——整棵树的账由下面的 copy tree 出。

三块内存各自记账：arena 内堆/栈（分配时实时跟踪）、mailbox（`Proc.mbox_bytes`）、
拷进 actor 的那棵树（进不去时估算）。**堆外 malloc（C 模块 buffer 等）不记账。**

（本例是「当前 actor 自己分配不出」→ `'oom` 隔离，进程其余部分照跑。另一种是
「往别人那儿拷不进去」，那条路线是 fatal，报告形状见 §1.3。）

### 1.3 一次进不去的拷贝：copy tree / dedup / asked by

值本身装不进 arena 时（`spawn` 闭包 / `send` 的搬运），报告会先打四行再 `fatal`：

```console
$ TA_ACTOR_HEAP=65536 ./tinyactor run test/crash/oom-incoming-too-big.ta
tavm:   copy tree: 80.1 KiB in 7 objects (string 5, clos 1, tuple 1), 1 immediates
tavm:   copy tree dedup: 16.0 KiB in 3 objects (x2.3 repeat)
tavm:   largest: string     16393 B "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"
tavm:   copy asked by pid 0 at main (fn 3) <- ? (fn 0)
tavm: fatal: actor heap arena exhausted (cannot reserve arena room for an incoming copy) — pid 1: arena 0 KiB, heap 0 KiB, stack 0 B, mailbox 0 msgs / 0 KiB, need 82080 B, cap 64 KiB. Raise TA_ACTOR_HEAP (bytes) to give each actor a bigger arena.
```

读法：

- `copy tree`：这棵树总共多大、几个对象、按形状计数，还有**立即数**计数（立即数不占
  堆，单独列出来免得被算进对象数）。
- `dedup … (xN repeat)`：去重后多大。`xN repeat` = 同一个堆对象被数了 N 次——闭包按值
  抓环境、树拷不保共享，同一份 deps 被 13 个闭包各抓一份就乘成 ×100 量级（PR #661 的
  ai6 案例：38.9 MiB 去重后 275 KiB，×100.3）。
- `asked by pid N at <fn> <- <fn>`：**谁要的**——发起这次搬运的 actor 的栈，一行写完
  （leaf→root，`<-` 分隔，上限 30 帧）。没有这一行，报告只能说「有人往新 actor 塞了
  39 MiB」，说不出是哪一行 `spawn`/`send`。
- 注意这条路线是 **fatal（进程 abort）**，不是 `'oom` 隔离：闭包/消息拷贝没有「半边
  成功」的中间态，进不去就没得救。

### 1.4 把拷贝剖开：`TA_COPY_SKETCH=1`

默认关（有成本：拷贝时要多走一遍树）。开一次、复现一次 OOM：

```console
$ TA_COPY_SKETCH=1 TA_ACTOR_HEAP=65536 ./tinyactor run test/crash/oom-incoming-too-big.ta
tavm:   copy tree: 80.1 KiB in 7 objects (string 5, clos 1, tuple 1), 1 immediates
tavm:   copy tree dedup: 16.0 KiB in 3 objects (x2.3 repeat)
tavm:   largest: string     16393 B "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"
tavm:   copy asked by pid 0 at main (fn 3) <- ? (fn 0)
tavm:   sketch (TA_COPY_SKETCH=1; 90 行内，只展开 >8 KiB 的孩子):
tavm:     [0]  80.1 KiB  Five
tavm:       [0]       0 B  
tavm:       [1]  16.0 KiB  xxxxxxxx... (16384 B)
tavm:       [2]  16.0 KiB  xxxxxxxx... (16384 B)
...
```

它回答「这 80 KiB 具体花在哪一串槽上」：`[n]` 是槽位号，后面是子树字节数 + 构造子名
/ 内容预览。限制：最多 90 行、只展开 > 8 KiB 的孩子（所以上面 `[0]` 那个 0 B 的槽
没有被展开）。不要长期开着跑。

## 2. TA 栈当成值：`vm.backtrace()`

```ta
import "tinyactor:lib/vm" as vm
import "tinyactor:lib/result"

pub fn read_all(path : String) -> result.Result(String, String) {
  match try_read(path) {
    result.Ok(s) -> result.Ok(s)
    result.Err(e) -> result.Err(e <> "\n" <> vm.backtrace())  // 在错误发生处抓
  }
}
```

跑出来的 `Err` 文本（栈跟错误值一起传下去，而不是等崩了才有）：

```
empty path
at read_all
at main
```

返回 `"at <fn>\n"` 每帧一行，leaf→root，上限 64 帧 / 4 KiB；无帧返回 `""`。
与 CRASH 报告的差别：匿名帧（entry 跳板）被跳过（不出现 `at ?`），因为它是值的形态、
要干净地拼进错误信息。

**用途**：把栈挂在错误上往上传。捕获点常常离现场很远，栈要**在发生处**抓，
跟着错误值一起传递。现有样例：`test/basic/backtrace_test.ta`。

**只能抓自己**。`vm_walk_stack` 读的是本 actor 的「已发布现场」（`p->pc / p->base /
p->sp`），而这组寄存器只在预算边界（TICK）和临终（`PROC_DIE_ISOLATED`）写回；
别的 actor 此刻正在另一个 worker 上跑，它的 pc 在 C 寄存器里，跨线程去读要么读到半
更新的一帧、要么和 `proc_die` 的 `free(p->mem)` 撞车。所以「按 pid 取栈」不是少写
一个函数，得先有「别人发消息请求、它自己抓一份回来」的协议。

## 3. 时间花在哪：采样 profiler → 火焰图

### 3.1 跑完出图

`tinyactor run` **不转发** `--profile`，所以要 build 后手工跑 tavm：

```console
$ ./tinyactor build prog.ta /tmp/prog.tabc
$ ./tavm --profile=/tmp/prof /tmp/prog.tabc [prog args...]
profiler: 3234 samples, 37.4 ms TA execution time (39.9 ms wall; sampling covers the run loop, not image load)
top-4 by self time:
  100.0%       37.4ms  churn
    0.0%        0.0ms  main

$ cat /tmp/prof.folded
fn#0;main;churn 37417
fn#0;main 17

$ flamegraph.pl /tmp/prof.folded > /tmp/prof.svg     # 火焰图
```

- `<base>.folded`：Brendan Gregg 折叠栈，`flamegraph.pl` 直接吃（`brew install
  flamegraph` / perl 版都行）；`<base>.json`：speedscope 格式，拖进
  <https://www.speedscope.app> 看左右对齐的 icicle 图。
- `--profile` 不给 `=base` 时 base 默认 `profile`（写当前目录）。
- 采样是**确定性预算边界采样**：每 1000 条指令记一次 `CLOCK_MONOTONIC`，归给当时的
  TA 栈。不是 SIGPROF——所以没有跨线程读栈的竞态；C 内建调用的耗时落在调用它的 TA
  帧上（不会变成一串神秘 C 帧）。
- 两个已知瑕疵：① 短于一个预算块的函数可能一次都采不到；② 入口跳板在 folded 里
  显示成无名帧 `fn#0`（不影响看热点，只是难看）。

### 3.2 长跑进程中途出图（不重启）

两条路：

```console
# a) 从外面打：第一次 USR2 武装采样器（不需要 --profile），之后每个 USR2 出一份
$ mkdir -p /tmp/profd                       # 目录不会替你建，缺了就只报一行 cannot write
$ TA_PROF_REQ=/tmp/profd ./tavm prog.tabc &
$ kill -USR2 <pid>
profiler attached (SIGUSR2); next USR2 dumps to /tmp/profd/prof-<n>   # 第一次：只武装
profiler dump written: /tmp/profd/prof-1.{json,folded}                 # 之后每次一份，采样继续
#    （未设 TA_PROF_REQ 时 USR2 是空铃铛：不武装、不杀进程）

# b) 程序自己调：需要 --profile 且 TA_PROF=1
$ TA_PROF=1 ./tavm --profile=/tmp/p prog.tabc
#   程序里： vm.prof_dump("/tmp/live")   # 0 = 写好 / -1 = 未武装或路径坏
$ cat /tmp/live.folded
```

`vm.prof_dump` 在调用者线程里**同步**写（没有信号、没有跨线程读栈），写的是到目前为止
的累计快照，写完继续采样；`prof_finish` 的收尾 dump 是另一份。

## 4. 活体体检：`tinyactor attach`

不崩不慢、只是想问「里面现在什么情况」—— 进程开一个 Unix socket，你从终端连上去一条条问（机制与协议在 [inspect-design.md](inspect-design.md)）。

### 4.1 服务端：在程序里开一个 socket

```ta
import "tinyactor:lib/inspect"
// 在 main 里：
let rc = inspect.serve_unix("/tmp/ta.sock")  // 0 = 建好了；-1 = sun_path 超长 / 已有服务 / 绑不上
...                                          // 你的程序照常跑（服务线程不是调度器池线程）
let _ = inspect.stop()                       // 停服务线程、join、删 socket（幂等）
```

同一时刻只服务一条连接：第二个并发连接立刻回 `-32000 busy: a connection is already being served`。

### 4.2 客户端：三种形态

```console
$ tinyactor attach /tmp/ta.sock                    # REPL（? 打命令表，quit 退出）
$ tinyactor attach /tmp/ta.sock --json             # 自己写 JSON-RPC，一行一问一行一答
$ tinyactor attach /tmp/ta.sock where 9            # 一次问完就退
$ echo "mem 91" | tinyactor attach /tmp/ta.sock    # 从 stdin 喂命令（非 tty 不打 ta> 提示符）
```

退出码：`0` 成功 / `1` 服务端拒了这条命令 / `2` 连不上、握手失败或参数写错。`--json` 的一次性
形态回一个信封（`where` → `{result:{info,stack}}`、`flame` → `{result:{files,top}}`、`mem PID --diff` → `{result:{before,after}}`），单方法命令即该方法的原始响应 —— 能直接 `jq`；信封的 `id` 是**这条命令的第一条请求**（握手占 1 ⇒ 从 2 起），不是最后一条。
`--json ps` 是客户端合成的分片流式信封 `{"id":2,"jsonrpc":"2.0","result":{"procs":[…],"truncated":bool}}`
（`truncated` 由客户端根据 `--limit` 或是否还有下一页合成，不取 `proc.list` 自己的同名字段）：
`rc=0` ⇒ stdout 恰一份合法 JSON；`rc≠0` 且已打过至少一页 ⇒ stdout 是半截文档、stderr 给原因。
元命令 `?` / `quit` 在 `--json` 下不发请求、不打信封，stdout 为空。

### 4.3 子命令

| 输入 | 打什么 |
|---|---|
| `ps [--state S] [--name SUBSTR] [--limit N]` | 一行一个 actor：`PID STATE NAME MBLK / MB ARENA HEAP`（`MBLK / MB` = 还没取的消息条数 / 字节；`S` ∈ `running`/`wait_recv`/`wait_io`/`dead`；`--name` 是字面子串不是正则；流式输出、边翻边打） |
| `where PID` | 状态 + arena/heap/`gc_trigger`/`gc_pending` + 邮箱 + `watchers` + 栈（最常用的那条） |
| `dump [--limit N]` | 每个 pin 得住的 actor 一份栈 |
| `mem [PID] [--top N] [--diff 5s]` | 不带 PID：`peak_rss_bytes` + arena / heap / 邮箱汇总 + top actor；带 PID：类型直方图 + 最大对象 + 预览，`--diff` 隔 N 秒采两次打差分（无差打「无变化」） |
| `oom` / `vm` | 最近一份 `'oom` 报告原文（没人 `'oom` 过 → `report null — …`）/ 进程级计数：actor 数、worker 忙闲、队列、邮箱字节 |
| `flame cpu\|alloc [SECONDS] [--out DIR] [--sample BYTES]` | top 10 栈 + 落盘文件路径（缺省采 5s、`--out <cwd>/ta-flame/`；相对路径按客户端 cwd 解析，打印绝对路径） |
| `events on sched,gc` / `off` / `events` | trace sink / 组位图 / dropped（缺省 sink `<cwd>/ta-trace/`，`--out DIR` 改；目录由客户端 `mkdir_p` 建，服务端只 `stat`，不存在回 `-32602`） |
| `?` / `quit` / `<method> [--param VALUE …]` | 命令表 / 退出 / 原始方法直通（如 `proc.info --pid 1`）；REPL 一行按空白切分，不支持引号 |

### 4.4 两个记号：`?` 与 `!`

```console
$ tinyactor attach /tmp/ta.sock where 1
pid 1  keeper  state wait_recv  exact true
  arena 512 B   heap_used 48 B   gc_trigger 0 B   gc_pending true
  mbox 0 msgs / 0 B   recv_deadline_ms -   watchers []
  frames:
    heap_keeper
    run_heap>lambda#160
$ tinyactor attach /tmp/ta.sock where 3
pid 3  spin  state running  exact false  ?
  arena -   heap_used -   gc_trigger -   gc_pending -
  mbox 3 msgs / 72 B   recv_deadline_ms -   watchers []
  ! exact: false — 这个状态 pin 不住栈，frames 是空的（不是「没有栈」）
```

- `exact:false`（行尾标 `?`）= 这个状态读不到栈：`running`（此刻在某个 worker 上跑）与 `wait_io` 的现场 pin 不住，**不是「没有栈」**（§2 讲过为什么）；只有 `wait_recv` / `dead` 是 `exact:true`。
- `! truncated: true — …` = 这份输出不全（栈撞 64 帧上限、一页没扫完、`mem PID` 扫到 200k 对象 / 8 MiB 就停、`watchers` 只列前几个）—— 别当全量读。
- 结果走 stdout、提示与拒绝走 stderr ⇒ `attach <sock> where 9 > stack.txt` 是干净结果。

### 4.5 火焰图：`flame cpu` / `flame alloc`

```console
$ tinyactor attach /tmp/ta.sock flame cpu 5s --out /tmp/ta-prof
files: /tmp/ta-prof/prof-4.json (413 B)  /tmp/ta-prof/prof-4.folded (18 B)
top stacks by time:
  100%  986ms  spin_until
open /tmp/ta-prof/prof-4.json at speedscope.app，或 `flamegraph.pl /tmp/ta-prof/prof-4.folded > /tmp/ta-prof/flame.svg`
```

- **谁开的谁关**：先问 `prof.status`；进程已经在采（`--profile` 或 USR2 武装的）就只
  `prof.dump`（多打一行「这个进程已经在采：只 dump，不停 —— 谁开的谁关」），没在采才
  `prof.start` → 等够秒数 → `prof.stop`，并取它回包里的 `last_dump`（不再多打一轮
  `prof.dump`；超时没武装上会补发幂等的 `prof.stop`，提示「已尝试停止（prof.stop 幂等）」）。
- 要的那种没武装（对 `--profile` 的进程跑 `flame alloc`）不静默给空表，直接回「alloc 采样未武装（不能中途加开，需在非 `--profile` 的进程里由 `prof.start` 武装）」，退出码 2。
- `flame alloc` 出 `alloc-<n>.{json,folded}`，权重是**累计分配量**（不是活集）；默认采样档 256 KiB，小堆 actor 跨不过一个档 ⇒ 空图就降档：`flame alloc 5s --sample 4096`。
- 文件落在 `--out DIR`（缺省 `<cwd>/ta-flame/`，相对路径按客户端 cwd 解析成绝对路径再发服务端，
  打印的也是绝对路径）；`top stacks` 只是文字摘要，真看图照 §3.1：`.json` 拖进 speedscope.app，`.folded` 喂 `flamegraph.pl`。

## 5. 事件流：trace sink → Perfetto

默认全关，应用自己开。

```ta
import "tinyactor:lib/trace"

fn main() {
  let _ = trace.set_sink("/tmp/tr", 4, 1048576)   // 目录、文件数、每片大小（默认 4 × 1 MiB）
  let _ = trace.enable("sched")                   // spawn / send / die / run / park
  let _ = trace.enable("gc")                      // 每次 GC 一条
  ...
}
```

- **runtime 组**：`"sched"`、`"gc"`、`"all"`。`trace.set(list["sched","gc"])` 精确设定；
  `trace.disable(...)` 关；未知名字（业务词汇、拼错）是 no-op——C 层不认识业务词汇。
- **业务侧**：`trace.emit(payload)` 单点事件、`trace.span(payload)` 打 B/E 分段。payload
  是调用方拼的 JSON `{"name","phase","cat","fields"}`（span 再加 `spanId`/`parentSpanId`），
  emit/span 都不解析、不过滤。`span` 额外 append 到 `trace-spans.bin`，**环被覆盖后
  span 层级仍在**。
- 一个进程只能 `set_sink` 一次（一次运行一条事件流）；`trace.dropped()` 看丢弃计数
  （队列满 / 单条超长）；`trace.flush()` 排空 + fsync，只在断言和退出路径用（阻塞）。

解码：

```console
$ ./tools/trace_decode /tmp/tr/trace-*.bin               # jsonl，一行一条
$ ./tools/trace_decode --perfetto /tmp/tr/trace-*.bin    # Chrome / Perfetto 可加载
```

`sched` + `gc` 全开、两个 actor 各自分配一堆字符串（`TA_GC_STRESS=20` 逼出 GC），
jsonl 是下面这样（选摘，`...` 是中间省略的上百条）：

```
{"ts_ns":58000,"file":1,"kind":"spawn","flow_id":1,"a":0,"b":1,"c":0}
{"ts_ns":59000,"file":1,"kind":"send","flow_id":1,"a":0,"b":1,"c":0}
{"ts_ns":62000,"file":1,"kind":"gc","a":0,"b":16,"c":0}
{"ts_ns":63000,"file":1,"kind":"gc","a":0,"b":32,"c":0}
...
{"ts_ns":194000,"file":1,"kind":"die","a":1,"b":-1,"c":0}
{"ts_ns":195000,"file":1,"kind":"run","flow_id":1,"a":1,"b":0,"c":136000}
```

字段语义（`src/trace.c` 的 emit 点，三个 int32 槽 `a/b/c`）：

| kind | a | b | c |
|---|---|---|---|
| `spawn` | 父 pid | 子 pid | — |
| `send` | from pid | to pid | — |
| `die` | pid | 原因符号 id（`-1` = 正常退出） | — |
| `run` | pid | — | 本次切片 ns |
| `park` | pid | — | — |
| `gc` | pid | GC 后 live bytes | GC 耗时 ns |
| `drop` | 丢弃条数 | — | — |

两个读法上的坑：

- **`run` 一条 = 一个调度切片，不是一个 actor 的一生**。每次 `run_proc` 返回（TICK
  预算耗尽，或主动 park）就发一条——上面那个两 actor 的小程序一次跑出 200 条 `run`。
  想看「这个 actor 总共占了多少 CPU」要把它的 `run.c` 加起来。
- **`gc` 只在真发生了 GC 时才有**。活集小的程序可能一条都没有（想看就得逼它：
  `TA_GC_STRESS=1` 每次分配逼一次 GC，或把 `TA_ACTOR_HEAP` 调小）。

`run`/`gc` 的 `c` 是 **int32 纳秒**，超过 2.147 s 的切片被钳到 `INT32_MAX`（不会回绕成
负数）；`flow_id` 把 `spawn`/`send` 连到被触发的那段 `run`。`--perfetto` 里每条轨道 =
一个 actor（tid 就是 pid），`run` 是 `X` 持续块，`spawn`/`send` → `run` 连成 flow 箭头，
`gc` 是带 `args.live` / `args.dur_us` 的 instant 事件。

**`gc` 事件是目前唯一的活体内存曲线**：`(ts_ns, b)` 就是「某个 actor 的活集随时间」。
配上 `sched` 的 spawn/die，能看出是哪个 actor 在涨、涨之前发生了什么。

## 6. 程序覆盖率：哪个 TA 函数没跑到

```console
$ ./tinyactor build --cov prog.ta /tmp/prog.tabc      # 顺手写 /tmp/prog.tabc.covmap
$ TA_COV_DUMP_DIR=/tmp/covd ./tavm /tmp/prog.tabc     # 退出时落 cov-<pid>.cov
$ ./tinyactor run tools/coverage_html.ta <map> <dumps> out.html misses.txt sources.txt
```

`make coverage-ta` 是整条流水线（插桩 → 跑测试 → 合并 → HTML + `misses.txt`，门限
`COV_TA_MIN`）；`make coverage` 是另一条、测量 C 实现的行覆盖（`COV_MIN`）。
粒度是**函数入口**（phase 1）：一个函数只要进过就算覆盖，没有行级/表达式级数据。
详见 [coverage-design.md](coverage-design.md)。

## 7. 测试里怎么用到这些

- `test/run_crash_tests.sh`：崩溃/`'oom` 报告的输出断言（报告文本是契约，改格式要同步）。
- `test/basic/backtrace_test.ta`：`vm.backtrace()` 的行序与匿名帧规避。
- `test/run_cli_tests.sh`：trace 的六种 kind、selector、环覆盖、`--perfetto`、span 层级。
- `test/run_inspect_tests.sh` / `test/run_inspect_client_tests.sh`：`attach` 的服务端方法表与
  客户端渲染（`test/inspect/fixture.ta` 是那个能被 attach 的进程）。
- profiler 的 knob 在 `src/prof.c` 顶部注释里。

## 8. 旋钮表

| 旋钮 | 作用 | 什么时候用 |
|---|---|---|
| `TA_ACTOR_HEAP` | 每 actor arena cap（字节，默认 64 MiB） | 复现 OOM / 给大 actor 更多空间 |
| `TA_COPY_SKETCH=1` | copy tree 追加逐孩子字节表 | 查「这次拷贝大在哪一串槽」 |
| `NWORKERS` | worker 线程数 | 复现多线程相关的行为 |
| `--profile[=base]` | 采样 profiler，跑完出 `.folded`/`.json` | 慢了，找热点 |
| `TA_PROF=1` | 武装 `vm.prof_dump`（需同时 `--profile`） | 长跑进程自己中途出图 |
| `TA_PROF_REQ=dir` | 允许 SIGUSR2 中途出图（不需 `--profile`） | 从外面给长跑进程出图 |
| `TA_GC_STRESS=N` | 每 N 次分配逼一次 GC | GC 语义 / 搬运 / 收敛 bug |
| `make GC_DEBUG=1` | 打开 GC_ASSERT | 怀疑 GC 不变量被破坏 |
| `TA_DUMP_INTERNS=path` | 退出时 dump 全局 intern 表 | 查符号表膨胀 |
| `trace.set_sink` / `enable` | §5 | 要时间线 |
| `inspect.serve_unix(path)`（socket 路径） | 服务端自己选一个本地路径，客户端原样传 | 要 attach 一个长跑进程 / 把 socket 放固定位置 |
| `flame alloc --sample BYTES` | `alloc_sample_bytes`（默认 256 KiB，夹在 4 KiB–16 MiB） | `alloc` 图是空的：小堆 actor 跨不过采样档 |
| 一条连接（不是旋钮） | 第二个并发 attach 被 `-32000 busy` 拒 | attach 报 busy：先退出另一个客户端 |

## 9. 缺口（对照 Go）

Go 的 `runtime/pprof` 六件套 + `GODEBUG` 逐项对：

| Go | TinyActor | 差距 |
|---|---|---|
| CPU profile（SIGPROF） | ✅ `--profile` → folded / speedscope | 机制不同（预算边界采样），图是同一个 |
| goroutine 全量栈（`SIGQUIT` dump） | ✅ `attach` 的 `dump` / `where PID` | `RUNNING` / `WAIT_IO` 的栈 pin 不住（`exact:false`，§4.4），只能从 `flame cpu` 的采样里看到它们；`vm.backtrace()` 仍然只能抓**自己** |
| `heap` profile（活对象分布 + 调用点归因） | ⚠️ `mem PID` 给类型直方图 + 最大对象；`mem` / `vm` 给进程级账 | 没有「哪个调用点留下的」；`mem PID` 扫到 200k 对象 / 8 MiB 就停（`truncated`）；`heap.stats` 的 `arena_sum`/`heap_used_sum` 只覆盖 `actors_measured` 个（1M actor 实测 5 次中位数 38.7 ms，门 <100 ms，不再是「只有目标」） |
| `allocs` profile | ✅ `flame alloc`（档位级归因） | 归因到采样档不是语句；小堆 actor 要手动降档 `--sample 4096` |
| `block` / `mutex` profile | ⚠️ `ps` 的 `MBLK / MB` + `where` 的 `watchers` / `recv_deadline_ms` | 横截面有了，「等了多久、谁堵住了谁」的累计仍然空白 |
| execution trace | ✅ `trace.set_sink` + `trace_decode`；挂运行中的进程用 `attach` 的 `events` | 事件种类少，形状对得上 |
| `runtime.MemStats`（RSS / 系统占用） | ⚠️ `mem` 的 `peak_rss_bytes`（`ru_maxrss`）+ 各 actor 的 arena / heap / 邮箱 | 只有峰值 RSS，没有「此刻 RSS」；堆外 malloc 不记账 |
| `GODEBUG=...` 一组 | ⚠️ `TA_GC_STRESS` / `GC_DEBUG` / `TA_DUMP_INTERNS` | 零散，且只在源码注释里有文档 |
| `go test -cover` | ✅ `build --cov` / `make coverage-ta` | 函数入口粒度 |

按「查问题有多难」排，还剩三条：

1. **正在跑的 actor 的栈**。`attach` 能给你状态、邮箱和内存账，但 `RUNNING` / `WAIT_IO`
   的栈 pin 不住（`exact:false`，§4.4）—— 只能靠 `flame cpu` 的采样看见（§4.5）。
2. **进程级内存的「此刻」**。`mem` 的 `peak_rss_bytes` 只是 `ru_maxrss` 峰值；堆外 malloc
   （C 模块的 buffer 等）仍然不记账。
3. **等待的横向视角**。`ps` 有每个 actor 的邮箱计数 / 字节、`where` 有 `watchers` 和
   `recv_deadline_ms`，但没有「等了多久、谁堵住了谁」的累计。

怎么补是另一个话题，这里只记录现状（活体体检的设计在 [inspect-design.md](inspect-design.md)，
它的 §7 写了边界与风险、§9 写了非目标）。