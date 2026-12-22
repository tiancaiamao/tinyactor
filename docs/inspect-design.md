# Inspect 设计（活进程内省：runtime 出能力，应用决定开在哪）

状态：设计已获用户批准，**实施中**（分支 `feat/inspect`）。r16 判 APPROVED；r17 按用户要求
「lib 优先、src 精简」修订了分层（§5.1.1），**实施以 §5.1.1 为准**。目标读者：要实现它的人
+ 要接它的宿主（ai6）+ 想先知道「长什么样」的用户 —— **直接看 §5.9**。
> 行号基准：正文行号在 `50bf398` 上逐条核过；`origin/main`（`8d5aff6`，#668）其后在
> `ta.h`/`src/api.c`/`src/scheduler.c` 共加了十几行，个别行号会漂 —— **按符号名 grep 定位，别信行号**。

## 1. 一句话

inspect 是把运行中的 VM 变成**可自省环境**（live inspect environment）：把 runtime 里已有的
debug 能力（阻塞边界的现场发布、栈走查、per-actor arena 与邮箱记账、arena 直方图、
采样 profiler 与火焰图、trace、分配归因）从「只在自己代码里、只在崩溃那一刻、只到 stderr，
或者必须重启时带开关」提升为**进程活着就能问**的接口，并补上今天答不了的那几问。
而且**调度器卡死时仍然答话**。

**一切调试能力只有一个入口**：`tinyactor attach <socket>` + 一张命令表。不另造工具、
不要求重启、不要求预先带开关：栈、堆、内存账、OOM 现场、CPU 火焰图、分配火焰图、事件流
都在同一处，回同一种 JSON（§5.5），吐同一种 folded / speedscope 文件（§5.8）。
用户视角的完整样例在 §5.9。

它要回答的问题（按这个清单审设计，别按命令表审）：

| 问 | 今天 | inspect 之后 |
|---|---|---|
| 现在有哪些 actor？哪个是我关心的那个？ | 答不了（无枚举） | `proc.list` / `inspect.name` |
| 它停在哪？ | 答不了（读不到别人的栈） | `proc.stack` / `vm.dump`（parked 给精确栈） |
| 它手里攒着什么？ | 只有死亡那一刻的 stderr 报告 | `proc.info`（邮箱计数/字节、arena 大小、等待 fd/超时） |
| 堆里到底是什么？ | 只有 `'oom` 时的 `gc_heap_report`（stderr） | `heap.objects`（类型直方图 + 最大对象） |
| 内存去哪了？谁在漏？ | 答不了（无进程级内存账） | `heap.stats` + 两次快照差分（§5.8） |
| 刚才那次 `'oom` 说了什么？ | 错过了就没了（只在 stderr） | `oom.last`（留一份报告） |
| 现在开 profiler / trace 来得及吗？ | 来不及（启动时定死） | `prof.start/stop`、`trace.set/groups` |
| 时间花在哪？ | 要启动时 `--profile`，或 `TA_PROF_REQ` + `kill -USR2` | `flame cpu 5s` → `prof-<n>.{json,folded}` |
| 谁在猛分配？哪条栈吃掉了 2 GiB？ | **完全答不了**（项目没有分配归因） | `flame alloc 5s` → `alloc-<n>.{json,folded}`（§5.8.1）|

## 2. 现状（改之前长什么样）

### 2.1 已有的能力

| 能力 | 入口 | 限制 |
|---|---|---|
| 崩溃现场（原因 + TA 栈） | `crash_report_write`（`src/scheduler.c:535`），`proc_die` 里 `:599`、`proc_oom_finish` 里 `:736` 各调一次 | 只在**死的那一刻**有这个现场 |
| 自己此刻的栈 | `vm.backtrace()`（`src/api.c:822`，声明 `lib/vm.ta`） | 只能抓**自己**（`vm_walk_stack`，`src/vm.c:59`，走 `vm->walk_stack` 钩子） |
| 采样 profiler | `tavm --profile[=base]` → `prof_init`/`prof_finish`（`src/prof.c:179`/`:487`） | 启动不带 `--profile` 就没有；**只能回答 CPU 时间**，没有分配维度 |
| 活进程此刻的火焰图 | `prof_arm`（`src/prof.c:461`，需 `TA_PROF_REQ=dir`）+ `kill -USR2`；或 `vm.prof_dump(path)`（需 `TA_PROF=1`） | **两个开关都在启动时定死**：`prof_attach_consume`（`scheduler.c:1266`）查门铃、门铃由 `on_signal`（`src/main.c:868`）消费 `SIGUSR2`（`:945` 无条件注册），armed 状态在 `vm->prof_live_armed`（`ta.h:782`）；`prof_dump_req`（`ta.h:786`）在 `worker_loop` 顶部消费（`scheduler.c:1304`）。输出只落文件（folded + speedscope json，`prof.c:31-32`），**查询不到「top 栈」** |
| 分配归因（heap profile） | —— | **不存在**：全仓只有一处 bump（`ta_inline.h:1117` 的 `p->heap_ptr += size`），没有任何按栈记账的采集器 |
| 事件流 trace | `trace.set_sink` / `trace.enable("sched"/"gc")`（`src/trace.c:519` 起，`trace_funcs` 在 `:725`，`src/main.c:783` 注册） | 只有**跑在自己代码里**才调得到；sink **一进程一次**（`trace.c:539-540`），没有 unset |
| 单个 actor 的元数据 | —— | **没有任何枚举/查询接口**：`vm->procs[]`（`ta.h:579`）只被 `vm_proc_lookup`（`scheduler.c:1245`）逐个点查，另有 `scheduler.c:636-645`（main 死后清算）与 `vm_free`（`api.c:315`）两处全表扫 |
| `'oom` 现场报告 | `gc_heap_report`（`src/gc.c:310-378`，`ta.h:1152`）：线性扫 arena，按 `HeapHeader->type`（`ta.h:99-104`，6 种）出**字节/对象直方图 + 最大 5 个对象的正文前缀**；`gc_copy_report`（`gc.c:548`，`ta.h:1162`，含 `copy_asker_report`/`copy_message_report`）报「一次进不去的拷贝」 | **只在死的那一刻**、**只到 stderr**（`fprintf(stderr, …)`），live 进程里拿不到；`ta.h:1149-1151` 还写着它只准对「arena 静止且完整」的现场调 |
| per-actor 内存记账 | `mem_size`/`heap_ptr`/`gc_trigger`/`gc_pending`（`ta.h:317-318`/`:398`/`:400`）、`mbox_bytes`（`ta.h:336`，注释明写它是「这个 actor 唯一一条不受 arena cap 约束的成长路径」）、arena cap 默认 64 MiB / `TA_ACTOR_HEAP`（`ta_inline.h:285-290`） | 有账但**没人读得到**：进程级汇总（RSS、arena 总和、GC 次数）根本不存在（全仓无 `getrusage`、无 gc 计数） |

### 2.2 缺口（`docs/debugging.md:22` §0 那句 + `:318` §8 的缺口表）

> **活着但不崩不慢的某个 actor 现在在干什么 —— 目前没有答案。**

三条具体缺口：枚举活 actor + 拿它的栈、横向看 mailbox/等待关系、进程级内存账。

再加两条**内存维度**的缺口（`docs/oom-isolation-design.md` 是自己承认的）：

- **heap profile 只在「死的那一刻、只到 stderr」**：`gc_heap_report` 已经是一份现成的
  per-actor heap 直方图，但只能被 `proc_oom_finish`（`scheduler.c:739`）与 `ta_arena_fatal`
  （`ta_inline.h:360`，随后 abort）调到；
  活着的 actor 堆里是什么、有没有一个 40 MiB 的 string 攥着，问不到。
- **leak 没有手段**：运行时无进程级内存账、无分配归因、无快照对比 —— 1M actor 的 RSS 门
  只在测试里看，跑起来以后「谁在涨」只能猜。
- **没有分配归因（heap profile）**：`gc_heap_report` 给的是**此刻活着的对象**按
  `HeapHeader->type` 的直方图（6 种类型），回答不了「这 2 GiB 是**哪条调用栈**分出来的」；
  而 CPU 火焰图（`prof.c`）只按时间记账 —— 时间高的不一定分配多（等锁 / 空转），
  分配高的也未必耗 CPU（一次性 copy 大 buffer）。**两个维度都得有，且用同一套输出格式。**

### 2.3 决定设计的五个既有事实

1. **安全点是现成的，不需要 STW。** 切片预算 `budget = 1000`（`src/vm.c:324`），到边界走
   `TICK()`（`:427`）→ `PUB_REGS()`（`:290`）→ `return R_YIELD`，worker 回到 `worker_loop`。
   发布现场（`pc/base/cbase/sp`）**只有这七处**（清单要全，否则「栈有多新」会判错）：
   TICK（`vm.c:431-433`）、`do_ccall` 入口（`vm.c:190-192`，仅 `pc/base/cbase`）、
   `do_ccall` 的 `prof_enabled` 块（`vm.c:194-203`：`:196-199` 发布四行 + `:200-201` 两处
   `prof_collect`）、ccall-yield 去 park
   （`vm.c:227-232`：`pc/base/cbase/sp` + `state` + `vm_wait_register`）、`PROC_DIE_ISOLATED`
   （`vm.c:88-95`）、`do_cfunc_die`（`vm.c:104-107`）、建帧（`scheduler.c:416-418`，只 `base/pc/cbase`）。
   （另有只改 `p->sp` 的局部写：`vm.c:254-262`、`:899`、`:929`、`:948`、`:961`，以及 `:290`
   的 `PUB_REGS()`、`scheduler.c:372`/`:758` —— 不刷新 `pc/base/cbase`，不影响上面的新鲜度上界。
   注：`vm.c:126-131` 的 `SP_SET`/`SP_ADJ` 宏只定义、零使用，别引用它们。）
   ⇒ 「已经 park 的 actor 有一份可读的现场」这件事今天成立；但**解释器内建 opcode 里分配时
   （`op_cons` 等，`vm.c:711-712` 只 `PUB_REGS()`）`pc/base/cbase` 是上一次发布点的陈值**
   —— 也就是最多 1 个 TICK 预算（1000 次控制转移 = TICK，`vm.c:324`）之前。这条事实决定了 §5.8.1 里
   「分配采样的栈有多准」，别把它写成「精确」。
2. **跨线程读栈今天没人做。** `prof_collect`（`src/prof.c:213`）与崩溃报告都只走**自己线程**的栈。
   本设计是第一个外部读者，安全论证必须自己立（§5.4）。
3. **`Proc` 内存很贵。** 1M actor 是硬门（`test/run_1m_actor.sh`，RSS < 1.5 GiB），
   `ta.h:295` 记着「内联比 pid 侧表低 ~7 MB」。**任何 per-Proc 新字段都要按能撑 1M 个来审**，
   本设计一个都不加。同理，`calloc(procs_cap, …)` 这种「按 pid 索引的侧表」也是 8 MB
   （`MAX_PROCS` = 1M，`ta.h:126`）——侧表也必须只存**真的用到**的条目。
4. **pid 永不复用。** `proc_new` 用 `atomic_fetch_add(&vm->next_pid,1)`，超
   `procs_cap` 就 abort（`scheduler.c:341-356`，注释明写 "pids are never reused"）。
   所以不要写「pid 复用怎么办」的代码，但要写「条目必须删，否则长跑进程的表会长到
   `procs_cap` 条」。
5. **`Proc *` 本身可以出锁持有。** 摘表后 Proc 退休到 `vm->retired`，只在 `vm_free` 释放
   （`scheduler.c:1240-1244` 注释 + `api.c:302-313`）。危险的对象是 `p->mem`，不是 `Proc *`。

## 3. 为什么改（具体痛点）

一次真实事故（ai6 的 `acp_server` actor 卡死）：进程活着、ctl 端口还通、TUI 死了，
`lsof` 能看到它在等，但——

- 不知道 VM 里有多少 actor、哪个 pid 是 `acp_server`（**没有枚举**）；
- 不知道它停在 `recv()` 还是停在某个 C 调用里（**读不到别人的栈**）；
- 想知道它的栈就得「重启 + 带 `--profile`」，而**重启就丢了现场**；
- 想开 trace 得改代码重跑，事故现场的时序也没了。

第二类痛点（'oom / leak）：一个 actor 被三万多条消息撑到 `'oom`，`gc_heap_report` 打到 stderr
的那份直方图——如果没人盯着 stderr 就永远丢了；同样，「这个 actor 是不是在漏」今天只能靠
「跑一天看看 RSS」这种外部观察，**进程自身答不了**。

## 4. 关键设计决策与取舍

| # | 决策 | 候选与取舍 |
|---|---|---|
| D1 | **runtime 只出能力；开不开、开在哪个 socket、要不要认证，全由应用决定** | ✗ runtime 自动开（要挑路径/端口，多一份部署口径）；✗ 只给 ai6 定制接口（换宿主就重写） |
| D2 | 服务端原语 `inspect.serve(fd)`，薄封装 `inspect.serve_unix(path)` | ✗ 只有 `serve_unix`（应用要自己 listen 时接不上）；两个都留，成本十行 |
| D3 | **传输中立**：给个已连接的 fd 就行，TCP/Unix/管道都能用；不加密不认证 | ✗ runtime 内置 token / AF_UNIX 权限策略（把部署安全策略塞进 VM）。安全边界=应用暴露面 |
| D4 | 协议 **JSON-RPC 2.0，一行一条**，带 `id` / `describe` 自描述 / 分页 / 显式截断标注 / 协议版本号 | ✗ 紧凑自定义二进制（要自带编码器+版本兼容，省下的字节不是瓶颈）；✗ MCP（见 D10）；✗ HTTP/REST；nREPL/CDP（要养活一套语义）。JSON-RPC 好处：任何宿主有现成库，agent 认得 |
| D5 | 命令面 **P0 = Tier 0 只读 + Tier 1 运行时开关**；Tier 2（`proc.send`/`proc.kill`/`eval`）**无限期推迟** | Tier 2 要跟着设计权限模型/审计/误伤代价，而定位问题的价值全在前两级。命令表是数据 → 以后加 Tier 2 不改协议 |
| D6 | 服务端常驻 **一条专用 pthread** 读 fd / 解析 / 答话 | ✗ 挂到 `io_poller`（它是调度器的一部分，要 join 才能收场，调度器卡住时它也不答话——正好在最需要时失效）；✗ 起一个 TA actor 当服务端（同上，还受 1000 指令切片影响） |
| D7 | **永不 STW、永不冻结 VM**，永久 best-effort，且**只对能真正 pin 住的 proc 走栈**（§5.3） | ✗ STW/quiesce（要等所有 worker 到齐，卡住的 worker 恰好到不了）；✗ 「乐观地读」= 会 UAF（§5.4 的反例）。pin 用既有的锁，不新造机制 |
| D8 | actor 名字：runtime 只给**机制**（`inspect.name(pid, s)` + 存储 + 报告里带上），内容/时机由应用定 | ✗ runtime 自动填（不懂业务语义）；✗ 完全不存、由应用本地 join（应用卡死时那张表也读不到——provider 必须在卡死时也能答话，所以名字要住在 runtime 里） |
| D9 | trace 分工：`trace.set` 运行时建 sink、`trace.groups` 运行时拨 selectors（词表由 runtime 定死：`sched`/`gc`/`all`，`trace.c:509`） | ✗ 应用自定义 selector 词表（C 层对业务词汇无知是既有设计）；✗ 把 trace 记录塞进 inspect 协议。**inspect 自身不留痕**：不进 trace、不打 stdout/stderr（inspect 自己一行日志都不输出；所以 `prof.stop` 不调 `prof_finish` —— 那个函数会往 stderr 打摘要并把 `ProfState` 拆掉；`vm_free` 兜底调它时，`ProfState.inspect_armed` 让它只清表、不写文件不打 stderr，见 §5.6） |
| D10 | 客户端 = **`tinyactor attach <path>`**（不是 `tavm attach`）。对外集成化工具只有一个名字 | 不自建 MCP server：CLI 命令 + 技能描述够 agent 用，多一层协议是纯负担 |
| D11 | **所有调试能力只有一个入口**：CPU 与分配的采样归因、火焰图、栈、堆、内存账、`'oom` 现场、trace 全部从 `tinyactor attach` 出；火焰图就一种输出（folded + speedscope json） | ✗ 另做一个 `ta-prof`/`ta-heap` 工具；✗ 每种数据一种格式；✗ 兼容 pprof 二进制；✗ 用两个采集器分别管 CPU 与分配（复用同一个 `ProfState` 与两个写文件函数，见 §5.8） |

## 5. 怎么做

### 5.1 分层

```
应用 (ai6 / 测试 / 任意宿主)
  │  import "tinyactor:lib/inspect"      ← 懒 dylib 模块（同 timer / net 的 import 写法）
  ▼
inspect.serve_unix(path) / inspect.serve(fd)      lib/inspect.c（新，C 模块）
  │  独立 pthread：listen/accept → 读行 → JSON-RPC 派发 → 写行；REPL 排版、JSON 编解码、
  │  TA 值构造（`inspect.*` 那组 cfunc）全在这个文件里
  ▼
VM 层的「配合面」（ta.h 声明；实现落在既有文件 api.c / scheduler.c / prof.c / gc.c / trace.c）
  ├─ 快照函数：加锁在内、返回普通 C 结构（槽分页、pin+走栈、arena 直方图、计数、'oom 报告、名字）
  ├─ 采集钩子：alloc 采样（ta_inline.h 一行 → prof.c）、ProfState 双权重 + dump 拆分、trace 两个薄入口
  └─ 收场钩子：VM 一个反向函数指针（照 timer_deadline_hook），vm_free / main.c:1001 调它停 lib 线程
```
**协议处理在 C 里，不在 TA 里** —— 服务端必须能在一个被卡住的调度器旁边跑。

#### 5.1.1 实施分层：lib 优先（r17 修订，用户要求）

inspect 是**可选库**，不是 VM 的必备能力。分工原则一句话：**src 只出「拿得到数据的函数」，
不出现 inspect 这个概念；线程、socket、协议、JSON、排版、TA 值、客户端全在 `lib/` 与 `tools/`。**

| 归属 | 内容 |
|---|---|
| **VM 层（src/ + ta.h）** | ① 快照函数（持锁在内、填调用方给的 C 结构，调用方不需要知道任何锁）：槽分页枚举、pin+走栈、arena 直方图（`heap_walk_hist`）、`vm.stats` 那组计数、`'oom` 报告缓冲、名字表（存储 + `proc_die` 删条目）；② 采集：alloc 采样钩子、`ProfState` 双权重与「锁内拷表 / 锁外写文件」拆分、trace 两个 `const char*`/mask 入口；③ 收场：VM **一个**反向函数指针（照 `ta.h` 的 `timer_deadline_hook` 范式），lib 在 `serve` 时登记、`stop` 时清，`main.c:995` 与 `vm_free` 调它；④ worker 请求槽 `inspect_prof_req`（`worker_loop` 认领后执行 prof 的 arm/dump —— 那两件事只准在 worker 上下文做） |
| **库层（lib/inspect.c，懒 dylib）** | 服务 pthread、unix socket / fd 接管、1 MiB 行缓冲与 `EINTR`、JSON-RPC 信封与错误码、**最小 JSON 编解码（自己写，C 线程没有 `Proc`，用不了 `lib/json.ta`）**、全部方法的派发与响应拼装、`describe` 命令表、`inspect.*` cfunc（把同一批快照函数的结果变成 TA 值）、per-VM 模块状态（照 `lib/timer.c` 的 `find_timer_state`，按 `VM*` 找；`stop`/收场钩子里释放）。一个 `.c` 文件（模块 = 一个文件，`docs/c-module.md` §1） |
| **库层（lib/inspect.ta）** | `external fn` 声明（`inspect.serve/serve_unix/stop` + `inspect.name/procs/proc_info/proc_stack/stats/heap_stats/heap_objects/oom_last`）；用法 `import "tinyactor:lib/inspect"`（与 timer / net 同一写法） |
| **工具层（tools/inspect_client.ta + `tinyactor` 脚本）** | `tinyactor attach` REPL / `--json` / 一次性命令 / leak 差分（§5.7） |
| **src 里不许出现的东西** | 任何 `#include` 到 lib、任何对 lib 符号的引用、`main.c` 里的模块注册（懒 dylib 由 `find_cfunc_autoload` 装载）、inspect 专用的 `vm_register_*`。`api.c` 的 `vm` 模块**不新增** cfunc（设计稿 r16 之前写的 `vm.name` 等 8 个原语改名为 `inspect.*`，落在 lib） |

VM 新增成员因此从四个变五个（多一个收场钩子指针）；除此之外 src 的改动都是「把既有函数抽薄 / 加一处钩子」，
不新增采集器、不新增调度器机制。`TA_ABI_VERSION` 随 ta.h 结构变更递增，模块全部重建
（现值 **12**，`ta.h:44`；11 = 分配采样半边的字段/入口，12 = profiler 输出半边 `ProfSnapshot`/`prof_dump_kinds`/`PROF_OUT_*`）。


### 5.2 新增接口（签名级）

`ta.h`：

```c
/* inspect：一条独立的服务线程。C 入口是 lib/inspect.c 的 cfunc
 * inspect_c_serve(fd) / inspect_c_serve_unix(path)（TA 名 inspect.serve / inspect.serve_unix），
 * 已有一个服务 → -1；收场靠下面这个钩子（ta.h:884），不导出函数： */
void (*inspect_stop_hook)(VM *vm); /* serve 成功时登记 inspect_stop（幂等：清钩子 → shutdown
                                    * 阻塞的 read/accept → join → 删 socket 文件 → 还状态）；
                                    * vm_free（src/api.c:660）与 main.c:1001 无条件调 */

/* 名字表（§5.2 / §7-10）：只存已命名的 actor，pid 索引的开放寻址哈希（api.c 私有实现；
   * 空槽 name == NULL，cap 是 2 的幂，0 = 没建表 = 0 字节）。cap 随已命名数增长，
   * 不按 procs_cap 预分配；由 procs_lock 保护，条目在 proc_die 清槽的同一段持锁区里删 */
void vm_proc_name_set(VM *vm, int pid, const char *s, int len); /* ≤32 B，重复命名=覆盖 */
const char *vm_proc_name_get(VM *vm, int pid);                  /* 无 → NULL。
                                      * ⚠️ 返回的指针指向表内内存，**只在持 procs_lock 的临界区内
                                      * 有效**（表会重建（rehash）、条目会被别的线程 free）—— 要带出去
                                      * 就用 strncpy 拷进栈缓冲 char name[33] */

/* 槽位分页枚举：offset/limit 都是「槽下标」语义，不是行序号（§5.5） */
int  vm_proc_scan(VM *vm, int offset, int max, int *out_pids, int *out_next); /* out_next：扫到底回 -1，对应 JSON 的 next_offset:null */
```

`lib/inspect.ta`（新；全部原语都在 `inspect` 一个模块里，`lib/vm.ta` 不动 —— 见 §5.1.1）：

```ta
// lib/inspect.ta
external fn inspect.serve(fd : Int) -> Int            // 0 ok, -1 err
external fn inspect.serve_unix(path : String) -> Int
external fn inspect.stop() -> Int
external fn inspect.name(pid : Int, s : String) -> Int
external fn inspect.procs(offset : Int, limit : Int) -> a  // List(Int)，必须带页：1M 个 cons 会把调用者打 'oom
external fn inspect.proc_info(pid : Int) -> a              // alist，nil = 无此 pid
external fn inspect.proc_stack(pid : Int) -> a             // List(String) 或 nil
external fn inspect.stats() -> a
external fn inspect.heap_stats() -> a                      // 进程级内存账 + top-N actor
external fn inspect.heap_objects(pid : Int, top : Int) -> a // 那个 actor 的堆直方图（只对 pin 住的状态有数）
external fn inspect.oom_last() -> a                        // 最近一份 'oom 报告，nil = 还没有
```

C 侧的内部分解（不是新采集器，只是把 `gc_heap_report` 的 walker 抽出来）：

```c
/* gc.c：纯读、不分配（就是 gc_heap_report 现有的那个循环，原样抽出） */
typedef struct { int objs; int bytes; } HeapBucket;      /* 下标 = type-1，到 HEAP_TUPLE */
typedef struct { int type, size, off; char preview[45]; } HeapTop; /* 最大的那几个对象 */
int heap_walk_hist(const Proc *p, HeapBucket *out, int top_n, HeapTop *top,
                   int max_objs, int max_bytes, int *out_truncated);
/* 两个预算（对象数/字节）任一到就停并置 truncated；gc_heap_report 改成它的 →stderr 薄壳 */

/* trace.c：既有 cfunc 要 Proc + 堆上的 HeapString（trace.c:519/593），inspect 服务线程两样都没有
 * ⇒ 把它们退化成薄封装，抽出下面两个入口 */
int trace_sink_start(VM *vm, const char *dir, int count, int64_t size);
int trace_groups_set(VM *vm, unsigned mask, int on);

/* prof.c：分配归因的采样钩子（§5.8.1）。热路径里只调前两个 inline，见下 */
extern _Thread_local VM *ta_tls_vm;      /* prof.c 定义；run_proc(vm.c) 入口置一次 */
/* ⚠️ 落点：`ta_inline.h` 是由 `ta.h` 底部 `#include "ta_inline.h"` 引入的，所以这两个 inline
 * 必须写在 `ta.h` 里那条 include **之前**（或者直接写进 `ta_inline.h`），否则
 * `proc_heap_alloc`（`ta_inline.h:1045`）看不到它 */
static inline int ta_alloc_prof_on(void) { /* 就是一次 TLS 读 + 一次 relaxed load */
    VM *vm = ta_tls_vm;
    return vm != NULL && atomic_load_explicit(&vm->alloc_prof_shift, memory_order_relaxed) != 0;
}
void alloc_prof_bump(Proc *p, int before, int after);  /* prof.c：算跳档字节 → 走栈 → 累加；
                                              * 首行 ps = acquire(&vm->prof); if (!ps) return;
                                              * 取锁必须 pthread_mutex_trylock：被占就丢掉这次样本
                                              * （理由见 §7-19 —— 本函数会在持 procs_lock 时被调） */

/* VM 新增成员正好五个：三个数据字段 + 一把专用 mutex + 一个收场钩子指针（一个都不进 Proc；ta.h:855-890 是 VM 尾部这几行） */
atomic_int alloc_prof_shift;   /* 初值 0（关）；prof.start 带 "alloc" 时置
                                * clamp(round_pow2(alloc_sample_bytes))，缺省 262144 ⇒ 18，
                                * 范围 [12,24]（4 KiB..16 MiB）。初值与 vm->prof_on（ta.h:855）同构，
                                * 置位只发生在 prof.start 被认领时 */
atomic_uintptr_t inspect_prof_req; /* §5.6 的投递槽（kinds + alloc_shift + dir*，见下面的 InspectProfReq）；
                                    * **认领/收口全走 atomic_exchange**，三处：worker_loop 顶部
                                    * （scheduler.c 的 inspect_prof_consume，正常武装）、lib/inspect.c
                                    * 的 prof.stop（撤销还没被 worker 认领的 start）、src/api.c 的
                                    * vm_free（进程收场兜底）。谁取出来谁 free（结构体与其中的 dir） */
void *oom_report;              /* §5.8 的 'oom 报告缓冲（8 KiB 文本 + 长度），配一把专用 mutex */
void (*inspect_stop_hook)(VM *vm); /* 收场钩子（照 timer_deadline_hook 范式）：lib/inspect.c 在 serve 时登记、
                                    * stop 时自清；vm_free 第一句与 main.c:1001 之前调它。NULL = 没起过服务 */
pthread_mutex_t oom_mutex;     /* 保护 oom_report。⚠️ vm_new 是 calloc ⇒ 必须显式
                                * pthread_mutex_init(&vm->oom_mutex, NULL)（照 api.c:217-223 那块既有
                                * 范式；对全零 mutex 调 lock 在 macOS 上是 UB —— PTHREAD_MUTEX_INITIALIZER
                                * 不是全零），vm_free 里 pthread_mutex_destroy */

/* prof.c：一个 ProfState 两个权重（ns / bytes）；既有 prof_arm 变成 kinds="cpu" 的薄封装。
 * 采样半边（§5.8.1）—— 热路径里只调上面两个 inline： */
int  prof_arm_kinds(VM *vm, const char *base, int kinds, int alloc_shift); /* PROF_CPU|PROF_ALLOC；档位夹 [12,24] */
void prof_collect_bytes(VM *vm, Proc *p, int64_t bytes); /* 与 prof_collect(prof.c:213) 同一个表、同一把锁 */
typedef struct { int kinds; int alloc_shift; char *dir; } InspectProfReq; /* dir 非空（lib 构造时校验） */

/* 输出半边（§5.6）—— **一个出口出 files + top**：两者吃同一份快照，同一个 n */
typedef struct { ProfEntry *entries; int count;
                 uint64_t total_ns, total_bytes, total_samples, total_alloc_samples,
                          wall_start_ns; } ProfSnapshot;
int  prof_snapshot_take(struct ProfState *ps, ProfSnapshot *out, uint64_t *out_seq); /* ps->lock 内深拷表 + ++dump_seq */
void prof_snapshot_free(ProfSnapshot *s);
int  prof_dump_kinds(VM *vm, const char *dir, int kinds, int top_n, char *top, int top_cap,
                     uint64_t *out_seq); /* → PROF_OUT_* 掩码（PROF_OUT_CPU_JSON|CPU_FOLDED|ALLOC_JSON|
                                          *   ALLOC_FOLDED，0 = 一个都没写成）；-1 = 没得 dump
                                          *   （dir==NULL / top_cap<0 / vm->prof==NULL / 拷表失败，
                                          *   此时 *out_seq 不动）。top 是文本契约（§7-33），一行不打印 */
/* prof.c 私有（不进 ta.h）：ProfState.inspect_armed —— prof_arm_kinds 置 1、prof_arm 标回 0，
 * prof_finish 见到它就只清表释放（§7-32） */
```

注册走**懒 dylib**范式（`lib/net.c:1179-1194` / `lib/timer.c:295-302`）：`lib/inspect.c` 导出
`vm_load_self`，里面 `vm_register_module(vm, "inspect", …)` 并登记 `vm->inspect_stop_hook`；
`src/main.c` **一行都不改**（`find_cfunc_autoload` 首次调用时装载）。Makefile 把 `lib/inspect$(MOD_SUFFIX)`
加进 `MOD_LIBS` / `TEST_DEPS`（四个变体 plain/_asan/_tsan/_cov 都由既有 pattern rule 产出）。

> **注（import）**：懒 dylib 模块**不是**宿主密封模块（`vm_seal_host_modules` 只冻结 `main.c` 注册的那批），
> 所以 `import "tinyactor:lib/inspect"` 走的就是所有模块同一条声明文件路径（与 timer / net 写法一致）——
> r16 之前写的「宿主模块必须路径式 import、裸 import 是 no-op」那段约束针对的是宿主注册方案，不再适用。

### 5.3 数据流：三路，都不冻结 VM、只读 pin 得住的

| proc 状态 | 回包 | pin 手段（判据 = 拿这个就能保证 mem 不变） |
|---|---|---|
| `WAIT_RECV` | 元数据 + **精确栈**（≤64 帧） | 拿 `p->mbox_lock` 后再核 `state == WAIT_RECV`。两条唤醒路径都要这把锁：`mbox_deliver`（`scheduler.c:189` 持锁 → `:215-219` 翻状态）、`recv_after` 超时（`:1043-1051` 先锁再翻）。没人唤醒 ⇒ 没有 owner ⇒ 没有 GC/oom/**释放**。（`state` 是例外：main 死亡清算在 `procs_lock` 下**不拿 `mbox_lock`** 就把挂起的 proc 批量标 DEAD（`scheduler.c:641`）——那条路不释放 `p->mem`，栈照旧可读，只是良性地提前变成 DEAD 行） |
| `DEAD`（槽还在表里） | 元数据 + **精确栈** | 拿 `vm->procs_lock` 且槽仍 == `p`（根据：清槽就在这把锁下、且早于 `free(p->mem)`，§5.4-2，**不需要改释放顺序**）。已无人能唤醒它，发布现场是它 park 时的现场 |
| `WAIT_IO` | 元数据（`wait_fd`/`wait_deadline_ms`），`exact:false, frames:[]` | poller 唤醒走 `vm->wait_lock`（`scheduler.c:1020-1028`），**不拿 mbox_lock** ⇒ 今天 pin 不住。要它也能走栈，得论证「持 `vm->wait_lock`」（唤醒与到期都在它下面，`:1021-1031`）或给 `Proc` 加 pin 字段——`wait_fd` 的读已经靠这把锁了（§5.5），走栈 P0 仍不做。⚠️ 写 `wait_fd` 的**还有第 4 个写者**：`proc_die` 的 `p->wait_fd = -1`（`:657`）与 `state = PROC_DEAD`（`:583`）都**不持** `wait_lock`；但紧跟着的 `vm_wait_unregister`（`:584` → `:808`）**无条件**取 `wait_lock`，所以「持锁读」与这两笔写被同一把锁排序，不是裸读写（实现者不用多改一处） |
| `RUNNING` | 只 `state` + `claimed` + 原子计数，`exact:false, frames:[]` | 帧在动、`p->mem` 可能被 GC/oom 换掉，**不读**。⚠️ `proc_new`（`scheduler.c:358`）一建出来就是 `PROC_RUNNING` ⇒ **runq 里排队的也是 running**，「running」只能读成「不在等消息」。要分「排队 vs 真在跑」得扫 `vm->runq`（持 `rq_lock`，1M 时 O(n)）——P0 不做（看 `vm.stats.rq_count`） |

**为什么不做「给 RUNNING 的 proc 挂个请求，让它下次安全点自己发布一份快照」**（方案 B）：
要给每个 `Proc` 加字段（请求位 + 代际号，哪怕 4 B ⇒ 1M = 4 MB，见 §2.3-3），
还要在 `TICK()` 热路径加分支。而**真正卡住的是 parked**（ai6 那次就是）。
留作方案 B 备案：per-Proc `atomic_int snap_req`，超时（200 ms）仍返回上次发布值并标 `"stale": true`。

**读 arena 的那几个命令（`heap.objects`）走同一套 pin**：它读的不是栈而是堆，但“会动 `p->mem`
的人”是同一批（§5.4），而 `gc_heap_report` 自己的前提就是「arena 静止且完整」（`ta.h:1149-1151`）。
所以 `heap.objects` 只对 `WAIT_RECV`/`DEAD` 给数据，其余状态回 `exact:false, by_type:[]`。

### 5.4 安全的边界：谁会动 `p->mem`

「拿锁 + 槽里是它」本身**不是** pin —— 有四个 `p->mem` 写者，其中三个不持 `procs_lock`：

| 写者 | 代码 | 持 `procs_lock`? | 还必须排除什么 |
|---|---|---|---|
| `proc_die` 释放 | `scheduler.c:705-710`（`free(p->mem)` / `free(gc_to)` / `proc_set_mem(NULL,0)` + 清 `gc_to`/`heap_ptr`/`gc_pending`） | 否（`:690` 已放，`:716` 才再拿；但**槽早在 `:605-608` 就已持锁清掉**，这就是 DEAD pin 的根据） | 需要 owner ⇒ 只能发生在 RUNNING 上 ⇒ 被 §5.3 的 mbox_lock pin 排除 |
| `proc_oom_finish` 换 arena | `scheduler.c:745-753` | 否 | 同上（自己线程、正在 die） |
| GC 换半区 | `gc.c:218` `proc_set_mem(p, p->gc_to, …)` | 否 | 同上（自己线程在跑） |
| `vm_free` | `api.c:295+` | — | 线程都已 join；**`vm->inspect_stop_hook(vm)` 须是 `vm_free` 的第一句（`api.c:659-661`，`if (!vm) return;` 之后），且 `main.c:1001` 也要先停（§5.6）** |

因此两条纪律：

1. **读栈只走 §5.3 那两种 pin**，其余状态一律不读栈。
2. **DEAD 那一行不需要改代码**：`proc_die` 在 `procs_lock` 下清槽（`scheduler.c:605-608`）
   **早于** `free(p->mem)`（`:705-710`）。互斥量意味着「读到槽 == `p`」的读者整个临界区都
   排在清槽之前，而 free 在清槽之后 ⇒ 「持 `procs_lock` 且槽 == `p`」今天就封住了这条 free；
   `mem_size`/`heap_ptr`/`gc_pending` 的写（`:705-710`）也在清槽之后，同理安全。
   所以 `resource_release_space`（`:703-704`）、`mbox_drain`（`:693`）、retire（`:716-719`）
   全部留原地；**`proc_die` 的释放顺序一行不改**（名字条目的删除落在 `:605-608` 那段持锁区，§7-10）。

锁序（既有锁图：`procs_lock` → `p->mbox_lock` → `wait_lock` 是一条**今天的传递链**）：`procs_lock`
→ `p->mbox_lock`（`proc_die` `:661-687`）、`mbox_lock` → `wait_lock`（`mbox_deliver` 持
`target->mbox_lock`（`:189`）时调 `vm_wait_unregister`（`:217` → `:821` → `:808` 取 `wait_lock`））；
而 `proc_die` 的 `:661` → `:687` `mbox_deliver` 就在 `procs_lock` 里 ⇒ **`wait_lock` 已在
`procs_lock` 临界区内被取过**（所以别把「两者从不嵌套」当事实）。
⇒ **仍不可新增反向边 `wait_lock` → `procs_lock`/`mbox_lock`** —— 否则成环
（`wait_lock` → `procs_lock` → `mbox_lock` → `wait_lock`）：一个持着 `mbox_lock` 的投递方就能
把整台调度器的唤醒路径卡死。所以 `proc.info` / `heap.stats` 在**一次** `procs_lock` 临界区里读到底：
`wait_lock` 是图上的正向边，只在 actor 处于 `WAIT_IO` 时才在其内取一下读 `wait_fd`（§5.5；
实现见 `src/api.c` 的 `vm_proc_meta`）。不要再拆回两段式 —— 两段之间状态照样会变（口径照
§7-11 best-effort），却让 `heap.stats` 对每个 actor 多付一遍锁/原子开销。
本设计新增的两把锁在图上各占一格：`ps->lock` 见 §7-19（新边 `procs_lock` → `ps->lock`，且只用
`trylock` 所以不被等待）、`oom_mutex`（§5.2）是**叶锁**：只在拷/比那 8 KiB 报告期间持有，
持它时不取任何其它锁，取它时也不与 `procs_lock`/`mbox_lock`/`wait_lock` 嵌套。

**锁粒度纪律**（`procs_lock` 是热路径锁：每次 spawn 拿一次、每次出队拿一次）：
一次持锁只处理一个 proc 的走栈；扫表按批（≤64 槽）拷出的是**槽下标，不是 `Proc*`** ——
`Proc*` 与走栈必须在**同一个** `procs_lock` 临界区内完成（放锁之后它就可能被清槽并 free，
§5.3 的 DEAD pin 就靠这把锁）；
**响应先拼进内存缓冲，出锁之后才 `write(fd)`** —— 一个读得慢的客户端绝不能拖住调度器。

### 5.5 协议

一行一个 JSON 对象（`\n` 结尾）：

```json
→ {"jsonrpc":"2.0","id":1,"method":"proc.stack","params":{"pid":7}}
← {"jsonrpc":"2.0","id":1,"result":{"pid":7,"state":"wait_recv","exact":true,
     "depth":3,"truncated":false,"frames":["worker_recv","worker_recv>lambda#3","main"]}}
```

**第一个命令必须是 `describe`**（版本握手 + 自省）；**服务端不记状态、不强制首包**（谁先来就先答谁，
未知方法回 `-32601`，错误码表见本节末尾），「先 `describe` 再干活」是客户端的义务（§5.9 REPL 三件事的第一件）：

```json
{"jsonrpc":"2.0","id":0,"result":{
  "protocol":1, "runtime":"tinyactor", "version":"…", "pid":12345, "workers":4,
  "methods":[
    {"name":"describe","side":"readonly","params":{},"summary":"命令表"},
    {"name":"proc.list","side":"readonly","params":{"offset":"int?","limit":"int?"},
     "max_limit":1000,"summary":"按槽下标分页列出 actor（含 dead）"}]}}
```

- `side` ∈ `readonly` / `mutating` / `dangerous`（P0 只有前两档）。
- **`describe` 的 `params` 就是 `inspect_methods[].params` 原文**（`lib/inspect.c:978`）：可选标量写类型
  后缀（`"limit":"int?"`），**可选数组写键后缀**（`"kinds?":["string"]` —— `["string"]?` 不是合法
  JSON，所以不那样写；§7-37）。
- **分页用槽下标**：`proc.list {offset?, limit?}`（`limit` 默认 100、上限 1000；`vm.dump`
  带栈，默认 20、上限 100），回 `{procs:[…], next_offset: 984|null, truncated: bool}`。
  `next_offset` = 下一条要扫的槽下标，`null` 表示扫到底了 —— 这样既不用为了 `total`
  扫全表（1M 槽的锁内扫描），也不假装是一致快照。**`proc.list` 的 `truncated` 恒 `false`**
  （它不采栈），翻页只认 `next_offset`（§7-27）。
- 过滤条件写死：**槽非 NULL 就列出**（`state` 可以是 `dead`）。
- 错误码：`-32601` 无此方法；`-32602` 参数错；`-32603` 内部错 / 行超长；
  `-32000` 运行时拒绝；`-32002` VM 收场中（§5.6）。
  两条 P2 落的 `-32602` 判据：**params 里有装不下的键名**（键名定长缓冲解不开 ⇒ 整条拒，派发层
  `params_keys_fit` 先过一遍，§7-36）；**`prof.dump` 要了没武装的 kind**（`"cpu sampling not
  armed"` / `"alloc sampling not armed"`，§7-38）。
- **目录归客户端建、服务端只 `stat`**：`prof.start`/`prof.dump`/`prof.stop`/`trace.set` 的 `dir`
  必须已经存在且是目录（否则 `-32602`，`lib/inspect.c` 的 `prof_dir_param` / `trace_set` 里的
  `stat` + `S_ISDIR`）；`tinyactor attach` 对 `--out` 解析出的绝对路径先 `fs.mkdir_p`
  （`tools/inspect_client.ta` 的 `events_setup` / `flame_go`）。服务端不建目录。

**字段可读性（实现者必读：哪些字段在非 pin 状态下必须回 `null`）**

`mem_size`/`heap_ptr`/`gc_trigger`/`sp` 都是**普通 int**，`gc_pending` 更糟 —— 它和
`gc_gate` 共用那一个字（`int gc_gate : 31; unsigned gc_pending : 1;`，`ta.h:399-400`），是个位域。
写者都是 owner 线程（分配、GC、arena grow，每个切片都在改）⇒ 对 `RUNNING`/`WAIT_IO` 的 actor
读它们就是 data race（TSan 会报）。所以：

| 字段 | `WAIT_RECV` / `DEAD`（pin 住） | 其他状态 |
|---|---|---|
| `arena`(=`mem_size`)、`heap_used`(=`heap_ptr`)、`gc_trigger`、`gc_pending`、`stack_depth` | 真值 | **`null`** |
| `mbox_count` | 真值 | 真值，但**要持 `p->mbox_lock` 短读**（`ta.h:331` 它是普通 int，写者都在锁里） |
| `mbox_bytes`、`state`、`claimed`、两个 deadline | 真值 | 真值（本来就是 atomic） |
| `wait_fd` | **`null`**（DEAD 之后这个值没意义；而且 `proc_die` 的 `p->wait_fd = -1`（`:657`）**不在** `procs_lock` 内，取锁在 `:661`） | 仅 `WAIT_IO`：**单独**持 `vm->wait_lock` 读（不持 `procs_lock`，§5.4 锁序），同一临界区内复核 `state == PROC_WAIT_IO` 才读 —— 三条唤醒路（`:919-922`/`:1020-1028`/`:1058-1061`）都在 `wait_lock` 下翻 RUNNING ⇒ 复核通过即没人在写；owner 的 `vm_watch_fd`（`vm.c:30-33`，无锁写）发生在 `vm_wait_register`（`:778-788`）取 `wait_lock` 之前 ⇒ 有 hb 边。`RUNNING` 时 `null`。**`proc.list`/`vm.dump` 不回 `wait_fd`**（批扫里拿不到这把锁） |

想不改就拿到真值只有两条路，都被拒了：每 TICK 再发布一份原子副本（每 `Proc` +4 B ⇒
1M 时 +4 MB，见 §2.3-3）；把它们改成 `atomic_int`（`heap_ptr += sz` 就变成 RMW，
`lock xadd` 在分配热路径上）。所以 **pin 住才报真值**，其余 `null` —— 客户端看到 `null`
就知道那个 actor 正在跑（`exact:false`）。

**拒绝表（`-32000` 只表示这几种，实现别自创）**

| 情况 | 判据 | 命令 |
|---|---|---|
| 已有 inspect 服务 | `inspect_state_start`（`lib/inspect.c`）查重时命中（同一 VM 只许一个 `InspectState`）；这一条**不走 JSON-RPC**，cfunc 直接回 `-1` | `inspect.serve` / `inspect.serve_unix` |
| 第二个并发连接 | accept 后立刻检测 busy → 回一条并 close（**不许让第二个连接阻塞在 read 上**） | 任何 |
| **正在采**（任一来源：`--profile` / `TA_PROF=1` / `TA_PROF_REQ`+USR2 / 上一次 `prof.start` 还没 `stop`） | `atomic_load(&vm->prof_on) != 0 \|\| atomic_load(&vm->alloc_prof_shift) != 0`（`ta.h:855`/`:870`；两个都是 atomic 门）**加一条**：槽里已有一份还没被 worker 认领的 `prof.start`（两个门都还是 0 的窗口，靠抢槽的 CAS 拦，抢不到同回 `-32000`、自己那份原地 free，§7-34） | `prof.start`（**不区分 kinds**：CPU 与分配共用一份 `ProfState`） |
| 已有 trace sink（一进程一次，`trace.c:539-540`） | `vm->trace_sink != NULL` | `trace.set` |

**P0 命令表**

| 命令 | side | 回什么 |
|---|---|---|
| `describe` | readonly | 上面那张表 |
| `proc.list` | readonly | `[{pid,name,state,claimed,mbox_count,mbox_bytes,arena,heap_used}]`（无 `wait_fd`，理由见下表；`mbox_count` 要持 `p->mbox_lock` 短读，一页 ≤1000 行 ⇒ 每页最多 1000 次锁进出，这就是页上限存在的理由之一） |
| `proc.info` | readonly | 单个裁决全量：上面 + `wait_fd` + `watchers`(pid 列表，**上限 32 条 + `watchers_truncated`**：`ta.h:346-348` 的数组无 cap，被 1000 个 `monitor()` 看着的 actor 会让响应在锁内无界增长) + `wait_deadline_ms`/`recv_deadline_ms` + `gc_trigger`/`gc_pending` + `stack_depth`。⚠️ `watchers` 必须在 §5.4 第二段的 `procs_lock` 里读（`watcher_add` 契约是调用方持它，`builtin.c:149-173` 的 `realloc` 在 `:160`/`:164` ⇒ 锁外读 UAF + TSan） |
| `proc.stack` | readonly | `{pid,state,exact,depth,truncated,frames[]}`；不信 §5.3 表的状态 → `exact:false, frames:[]` |
| `vm.dump` | readonly | `proc.list` 每项 + 各自 `frames`（分页同上） |
| `vm.stats` | readonly | `{active_procs,procs_count,procs_cap,busy_workers,nworkers,rq_count,wait_count,mbox_bytes_total}`；**`procs_count` 是普通 int（`ta.h:580`），必须持 `procs_lock` 读**（写者 `scheduler.c:362-365`/`:605-608` 都在锁里）；`procs_cap`/`nworkers` 建完不变，其余是 atomic。`mbox_bytes_total` **没有 VM 级字段**，和 `heap.stats` 一样是扫 `procs[]` 累加 `p->mbox_bytes`（`ta.h:336`，原子读） |
| `prof.start` | mutating | `{"dir":"string","kinds?":["string"],"alloc_sample_bytes":"int?"}`（`describe` 原文；`kinds` 缺省 = `["cpu"]`，空数组或未知名 → `-32602`；`alloc_sample_bytes` ≤ 0 → `-32602`） → 投递 arm（§5.6）→ `{armed:true, kinds, alloc_sample_bytes, out_dir, base:"<dir>/prof-live"}`；`kinds` 默认 `"cpu"`（保住既有 `prof_arm` 语义）；`alloc_sample_bytes` 默认 262144，先四舍五入到 2 的幂再夹到 `[4 KiB, 16 MiB]`（halfway 向上：6144 → 8192，`alloc_shift_round`；§5.8.1），JSON 回夹完的真实值。**`dir` 不存在（`stat` 不是目录）→ `-32602`**：`prof_write_file` 的 `fopen` 失败（`prof.c:434`）就返回 0 个文件、只往目标进程 stderr 打一行（D9 唯一残留），不校验就成了「说好了却什么都没有」。⚠️ 另注：`prof_dump_live`（`prof.c:469-485`）**成功路径也打 stderr**（`:483` `profiler dump written: …`，`ta.h:936` 的注释就这么写着）⇒ 不能拿它改成 inspect 版，要另起 `prof_dump_kinds`（§5.6），区别就是不打这一行 |
| `prof.dump` | mutating | `{"dir":"string?","kinds?":["string"]}`（缺省 = 本次 `prof.start` 会话的 `dir`/`kinds`；**没有 `prof.start` 会话（`--profile`/USR2）时必须自己传 `dir`**，不传 → `-32602`；从没武装 → `-32000`；要了没武装的 kind → `-32602`）→ 当场写一轮 `<dir>/prof-<n>.{json,folded}`（CPU）与 `<dir>/alloc-<n>.{json,folded}`（分配），**不停采样**（`prof_dump_snapshot` 语义，`prof.c:445`）；回 `{files:[…], top:{cpu:[{stack,weight_us,pct}],alloc:[{stack,bytes,pct}]}}`（top 各 10 条，栈用 `;` 拼、根→叶；`pct` 一位小数（0.0–100.0）；`pct` 的分母各算各的、都取自快照 —— CPU 是 `total_ns`、分配是 `total_bytes`，两张图不共用分母）。**top 就是为了 REPL 能直接打文字版火焰图，不用把大文件塞过 socket** |
| `prof.stop` | mutating | `{"dir":"string?"}`（同 `prof.dump` 的 `dir` 口径）→ **服务线程同步做**（§5.6）：先 `atomic_exchange(&vm->inspect_prof_req, 0)` **收口槽里那份还没被 worker 认领的 `prof.start`**（拿到了就 free 掉 —— 客户端说停了就不许它随后生效，§7-34），再 `atomic_store(&vm->prof_on,0)` + `atomic_store(&vm->alloc_prof_shift,0)`（`prof_on` 已是 atomic 门，`ta.h:855`；`alloc_prof_shift` 按 §5.8.1 新增为 atomic）→ 当场最后一轮 dump（同 `prof.dump`）→ `{armed:false, last_dump:{files,top}}`。**不投请求**：投了就拿不到 `last_dump`。**幂等**：已经停了（两个门都 0）就原样回上一次的 `last_dump`，不再 dump、不报错；「从没武装过」才 `-32000`（刚撤掉一份待认领请求那一次也不算，走幂等分支） |
| `prof.status` | **readonly** | `{cpu_armed, alloc_armed, alloc_sample_bytes, has_state, out_base, live_dir, last_dump}`；`last_dump` 是**服务线程自己**最近一轮 dump 的结果（不共享、无锁）；`out_base`/`alloc_sample_bytes` 回的是**本次 inspect 会话**记的（`prof.start` 回的 `base` 与夹完的字节；**没有 `prof.start` 会话时 `out_base` 是 `null`**、`alloc_sample_bytes` 是 `0`，不猜 `TA_PROF`），`live_dir` 来自启动期 `TA_PROF_REQ`（都是线程起来之前定死的）；`cpu_armed` = **`vm->prof_on`**（`ta.h:855`、采样门），**不是 `vm->prof_live_armed`**（`ta.h:860`，除启动期 `main.c:964` 按 `TA_PROF` 写一次 0/1 与 `scheduler.c:1273` 置 1 外运行期无清零，所以它不是「此刻在采」的可靠门）；`alloc_armed` = `alloc_prof_shift != 0` |
| `trace.set` | mutating | `{dir, count?, size?}` → 建 sink（一进程一次）→ `{sink_dir}` |
| `trace.groups` | mutating | `{groups:["sched","gc"], on:bool}` → `fetch_or`/`fetch_and`（`trace.c:610`/`:631` 本来就是原子的，**任何线程可调**）|
| `trace.status` | readonly | `{sink_dir, groups, dropped, bytes}`。⚠️ `bytes` 读的是 `TraceSink.file_bytes`（`trace.c:94`），现码是**普通 uint64、writer 线程独占写**（`:266`/`:297`，自身读 `:292`）⇒ 顺手改成 `_Atomic uint64_t`（写点走 atomic_store relaxed），不然 inspect 读它就是 data race |
| `heap.stats` | readonly | `{peak_rss_bytes, arena_sum, heap_used_sum, mbox_bytes_total, actors_measured, actors_total, top:[{pid,name,arena,heap_used,mbox_bytes}]}`（口径见 §5.8） |
| `heap.objects` | readonly | `{pid,exact,by_type:[{type,objs,bytes,avg}],total_objs,total_bytes,truncated,top:[{type,size,offset,preview}]}`；`by_type` **只列 `objs>0` 的类型**（照 `gc.c:349-360`，否则 `avg` 除零）；`type` 就是 `heap_type_name`（`gc.c:273-290`，六个 `case` 在 `:275-286`）那六个串 —— `pair`/`clos`/`string`/`bytes`/`resource`/`tuple`（对应 `ta.h:99-104` 的六个 `HEAP_*`），**不另造短名** |
| `oom.last` | readonly | `{report,ts_ms,truncated}`；没发生过 `'oom` → `{report:null}` |


**四条必须写清的语义**（否则实现者会各自发明）：

- **字符串一律过同一个 JSON 转义**（`"`、`\`、`<0x20` → `\uXXXX`/`\n`，非法 UTF-8 换 `?`）：
  三类字段都会破「一行一条」的 framing —— `oom.last.report` 本身就是**多行**文本，
  `heap_preview`（`gc.c:301-308`）会夹到 `HEAP_REPORT_PREVIEW`，但不核实 `len` 是否真是正文长度，
  并且只把 `<0x20`/`>=0x7f` 压成 `.`、`"`(0x22) 与 `\`(0x5c) 原样输出
  ⇒ `preview` 也能弄坏 JSON，`name` 是应用给的任意 ≤32 B（§5.2）可带换行/控制字符。
  不转义就是协议损坏 + 一行伪造响应。

- `prof.start` 的 `dir` 是**目录**（`prof_dump_live` 写 `<dir>/prof-<n>.{json,folded}`），
  而 `prof_arm(vm, base)` 的 `base` 是**文件基名**（`ta.h:940`；`prof_finish` 之后写 `<base>.json`）
  —— 两个参数名不同义，`prof.c:466-468` 的注释就在警告这个混淆。
  分配那份同构：`<dir>/alloc-<n>.{json,folded}`，序号与 `prof-<n>` 共用 `ProfState.dump_seq`
  （两种文件同一个 n，一看就知道是同一次 dump）。
- `prof.stop` **不是 `prof_finish`**：`prof_finish`（`prof.c:487-510`）会
  `prof_print_summary` 往 **stderr** 打摘要（`prof.c:365/370/404/410`）、并 `pthread_mutex_destroy` + `free(ps)` +
  `store(&vm->prof, NULL)`，而 `prof_collect`（`prof.c:213-215`）是「先读 `vm->prof` 再加 `ps->lock`」
  ⇒ 运行期调它、别的 worker 还在 `TICK` 里采样，就是真 UAF。终结留给 `vm_free`（`api.c:671` 已有兜底）。
  实现时同步改掉 `ta.h:934-939` 那段注释（「没有 off，arm 之后唯一的终点是 `prof_finish`」——
  `prof.stop` 的 `store(&vm->prof_on, 0)` 正好推翻它），否则下一个读者会以为 `prof.stop` 非法。
- `trace.groups` 的组名要在 **inspect 侧先白名单校验** `{sched, gc, all}`：
  `selector_to_group`（`trace.c:509-517`）对未知名返回 0，而 `trace_enable_fn`（`trace.c:604-606`）
  把 0 当成「业务名，不是 C 的错」返回成功 ⇒ 不校验就会静默接受 `["bogus"]`（场景 14 要的 `-32602` 就没了）。

**推迟（写在这里防止回头重提）**：`proc.send`/`proc.kill`/`eval`（Tier 2）、
`vm.heap`、`gc.run`（每 actor 自己的 arena，没有全局 GC；
替别人触发得靠调度器）、`trace.set on:false`（要新写 `trace_sink_stop`）、
RUNNING/排队的区分、WAIT_IO 的栈。

### 5.6 运行时拨动 prof / trace

`prof_arm` / `prof_dump_live` 只准在 **worker 正常上下文**调（`ta.h:937`）。所以
**只有 `prof.start` 投请求**：置 `vm->inspect_prof_req`
（action + kinds + alloc_shift + dir），worker 在 `worker_loop` 顶部
（`scheduler.c:1304` 现有 `prof_dump_req` 消费点旁边）接手，
**用 `atomic_exchange(&vm->inspect_prof_req, 0)` 认领**（就是 `:1304` 那行的范式，不然多个 worker 会重复执行）。
fire-and-forget：服务线程先回 `{armed:true}`，真状态用 `prof.status` 查。**没有等待、没有屏障。**

**`prof.stop` 之后可以再 `prof.start`**（`vm->prof` 仍非 NULL，`has_state:true` —— 因为不调
`prof_finish`）：重开**不再调 `prof_init`**（`prof.c:179-204` 的 CAS 会静默丢掉后来者的 `out_base`，
正是拒绝判据从前用它的理由）—— 只经本节请求置那两个门，`out_base`/`dump_seq` 沿用第一份。
所以 §5.7/§5.9 里「`flame` 来回跑几轮」成立，不会第二次就被 `-32000` 拒掉。

`prof.dump` 与 `prof.stop` **不投请求、服务线程同步做**：两者都只碰已发布的 `ProfState`
（acquire load → `ps->lock`）与两个 atomic 门，都不需要 worker 上下文（`ta.h:937` 限制的是
`prof_arm`/`prof_dump_live`）。**代价与理由**：`prof.stop` 若走投递，服务线程回包时还拿不到
最后一轮 dump 的文件名，`last_dump` 无从填起；同步做则一次往返拿全。
**同时改 `ta.h:929-932`**：把「都只准在 worker 上下文调用」限到 `prof_arm`/`prof_dump_live`，
写明 `prof_dump_snapshot` 只要求「不在信号 handler 里」（持 `ps->lock` 并发调安全）——
不改头注释就留下自相矛盾的契约。

`prof_dump_snapshot`（`prof.c:445-455`）就是「拿锁 → `prof_write_file`」，与线程无关
⇒ 服务线程直接同步做，客户端一次往返就能拿到 `files` + `top`（§5.7 的 `flame` 靠这个）。
**`prof_dump_kinds` 一行都不许打印**：既有 `prof_dump_live` 成功时会往 stderr 打
`profiler dump written: …`（`prof.c:483`）—— inspect 版去掉这行，否则违反 D9、也过不了场景 12
（「stdout 与 stderr 都没有 `profiler:`」）。
**顺手把 `prof_dump_snapshot`（`prof.c:445-455`）拆成两段**（新 `prof_snapshot_take` / `prof_snapshot_free`）：
`ps->lock` 内只拷四样 —— `entries` 表、每条 `frames` 各自的 malloc 拷贝、`ps->total_ns`
（`prof.c:305` 写 speedscope 的 `"endValue"` 用的）、`ps->total_bytes`（分配侧 `pct` 的分母，
§5.8.1 新增，写者是 `prof_collect_bytes`，同样只在锁下写）—— 装进
`ProfSnapshot {const ProfEntry *entries; int count; uint64_t total_ns; uint64_t total_bytes;}`
（两个分母都在里面：CPU 的 `endValue` 用 `total_ns/1000`，分配的用 `total_bytes`，§5.8.1 的
「weight 与 unit 参数化」）；签名 `prof_snapshot_take(ProfState *ps, ProfSnapshot *out, uint64_t *out_seq)`
在**锁内** `++ps->dump_seq` 一并带走 —— 出锁后再读 `ps->dump_seq` 就是与 worker 侧 `prof_dump_live`
（`prof.c:473-475`，也在锁下 `++`）的 data race；**放锁之后**才
`prof_write_file`，两个 writer 改吃 `(const VM *vm, const ProfSnapshot *s)`（`vm` 出锁后照旧可用：
两个 writer 都要 `prof_fn_name(vm, fid)`，`prof.c:313`/`:351`；回调类型见 `prof.c:421`）
—— 出口语义不变（返回 1/0、无 stderr 摘要），
`prof_dump_live`/`prof_finish` 一起受益。**另加一个 `ProfState.inspect_armed` 位**（`prof_arm_kinds`
    武装时置 1）：`prof_finish`（`prof.c:487-510`）见到它就**跳过** `prof_write_file`（`:496-497`）与
    `prof_print_summary`（`:499`）只清表释放 —— 否则一份纯 inspect 会话在进程退出时仍会留痕：
    stderr 两行 `profiler: …`（`:365`/`:370-373`/`:404`）+ 落 `<dir>/prof-live.{json,folded}`
    （目录被删还多一行 `profiler: cannot write …`，`:434`），D9 就不成立。
    **为什么必须拆**：既有采样点里 `vm.c:200-201` 那两处
`prof_collect` 是**持着 `p->mbox_lock`** 进的（`builtin.c:62` → `:64` `vm_yield_recv` 后返回、
`do_ccall` 侧解锁在 `vm.c:234`）⇒ 若不拆，等待 `ps->lock` 的窗口 = 整个写盘时长，期间
`mbox_deliver`（`scheduler.c:189`）与 `proc_die` 持 `procs_lock` 投 DOWN（`:661` → `:687`）
都会跟着等 ⇒ 就是「一 dump 卡住调度」。拆完窗口只剩拷表（O(entries)，微秒级）。
分配采样不等（`trylock`，被占就丢样本，§7-19）；场景 31 量的就是这个（残余）窗口。
残余窗口内 park 的 worker 仍会持 `mbox_lock` 等 `ps->lock`（`ps->lock` 是叶锁、不成环，
但 `procs_lock` 可能被握到拷表结束）—— 这点写进 §7-23，不假装不存在。
请求里的 `dir` 字符串由服务线程 `strdup`、**由认领者 free**（`atomic_exchange` 成功即所有权转移）；
这份残余在 `vm_free` 里回收（`src/api.c:663-671`，停服务钩子之后、`prof_finish` 之前）—— 必须
`atomic_exchange(&vm->inspect_prof_req, 0)` 取出来再 free（**置空才算幂等**：此时服务线程已 join，
没人会再来认领；`inspect.stop()` 也不碰它，不置空就是 double free）。

`trace.groups` 不用投递（原子位操作，任何线程可调）；`trace.set` 建 sink 只要求
`vm->trace_queues_count != 0`（`trace.c:536`，`vm_run` 起线程前就建好），也不需要 worker 上下文
—— 它需要的是「不能和已有 sink 并发建第二个」（拒绝表）。⚠️ 这个判据（`vm->trace_sink != NULL`，
`trace.c:539-540`）到发布（`:589`）之间还有 `fopen`/`rotate_file`/`pthread_create` —— 并发调
`trace.set` 会建两个 sink（败者泄漏 2 个 fd + 一个 writer 线程）。既有窗口，inspect 只是多一个
调用线程：P0 靠「一进程一次 + 拒绝表」压住，要真正封住得让判据与发布共用一个原子门（Tier 2）。

**收场**（三条路径都要对）：

- `-32002` 的谓词写死：**`atomic_load(&vm->stop) != 0`**（`vm_request_stop`，`scheduler.c:474-478`）；
  **白名单只有 `describe` 与 `oom.last`**，其余方法在这个窗口一律回 `-32002`。
  `vm_run` 收尾会把 `vm->stop` 清零（`scheduler.c:1460`）⇒ 这道门随之失效，那一刻起全部方法可答
  （线程已 join，表与 arena 都还在）。
- **两个 `prof_finish` 调用点之前都要停 inspect**：`main.c:996`（`if (prof_out)` 分支，早于
  `main.c:1009` `run_reset()` → `main.c:846` `vm_free`）与 `api.c:671`（`vm_free` 内）。只堵
  `vm_free` 不够：`vm_run` 尾把 `vm->stop` 清零（`scheduler.c:1460`）之后服务线程已「全部方法可答」，
  而它要等到 `main.c:846` 才被 join ⇒ 中间那段窗口里一个 `prof.dump`/`prof.status` 会去锁
  `prof_finish` 已经 `pthread_mutex_destroy` + `free` 掉的 `ps->lock`（`prof.c:502-509`）。
  所以 `main.c:1001`（`if (prof_out)` 那一行）**之前**无条件调一次 `vm->inspect_stop_hook(g_vm)`
  ——放在 `if` 里面就漏了不带 `--profile` 的形态（那时服务线程要撞的是 `main.c:846` 之后的 `vm_free`）。
- `vm_free` **无条件** 调 `vm->inspect_stop_hook(vm)`（幂等：`inspect_stop` 先把 `vm->inspect_stop_hook`
  置 NULL 再动手，`inspect.stop()` 已经调过的话这里是 no-op），
  **而且必须是 `vm_free` 函数体的第一句**（`api.c:659-661`，`if (!vm) return;` 之后）——
  也就是在 `api.c:671` 的 `prof_finish(vm)` 与 `api.c:672` 的 `trace_free(vm)` **之前**。
  晚于 `:299` 就已经是 UAF：服务线程答 `prof.dump`/`prof.status` 要读 `vm->prof`
  （`prof_finish` 在 `prof.c:502-509` free 掉 entries/frames/out_base/ps 并置 NULL），答
  `trace.status`/`trace.groups` 要读 `vm->trace_sink`（`trace_free` 在 `trace.c:490-505` free）；
  而 join 就在 stop 内部，所以「晚一点再 stop」自证不了安全。未 join 的服务线程还会被 TSan 报
  thread leak（`main.c:52-53`、`scheduler.c:1381` 都记着这条教训）。
- **`inspect_stop` 必须先把 `read()` 打断再 join**：REPL 形态下客户端保持连接，服务线程就
  阻塞在 `read(fd)` 上，光置停标记 + `pthread_join` 会永远等下去（只要有人 attach 着，进程就退不掉）。
  做法：置停标记 → `shutdown(fd, SHUT_RDWR)` → `read` 返回 0/`EINTR` 后服务线程立即退出循环 → join。
  listening socket 上**也用 `shutdown`** 把 `accept` 叫醒（`close` 唤不醒另一条线程里阻塞的 `accept`），
  叫醒后再 `close`。
- 退出漏斗（`atexit(poller_join_at_exit)`，`main.c:883`；实现 `main.c:69-100`）**根本不到
  `vm_free`**，收场靠 `exit()` 链里的 `_exit`（`main.c:50-60` 的头注释讲清楚了）⇒
  服务线程不会被 join，客户端看到的是 EOF/ECONNRESET。
  客户端必须把这个翻成「进程已退出」，不能卡在那里等一行。

### 5.7 客户端：`tinyactor attach`

加在 `tinyactor` 脚本的 `case "$CMD"`（`attach)` 分支）里，实现体是
`tools/inspect_client.ta`（`lib/net.ta` 的 `net.connect_unix` + `lib/json.ta`）。
**镜像不入库**：实现体是 `tools/inspect_client.ta`，首次 `attach` 编成
`tools/inspect_client.tabc`（被 `.gitignore` 的 `*.tabc` 覆盖）后走 `run_image` 通道
（`tinyactor` 的 `ensure_inspect_client_image` / `run_image`，参照 `ensure_tavm_driver`
的新鲜度检查 / mktemp+原子 mv）。镜像缺失或源码更新才重编（冷路径首次 ~2 s，之后常驻
编译开销为 0）；新鲜度只看源码自身，import 的 `lib/*.ta` 改了要手动重建镜像
（`tinyactor:900-935`）。`run` 通道每次都跑编译器，交互式路径不该付这个钱。

```
tinyactor attach <socket-path>                      # REPL，先 describe 校验 protocol==1
tinyactor attach <socket-path> --json               # 原始 JSON，一行一问
tinyactor attach <socket-path> proc.stack --pid 7   # 一次问完就退，退出码=命令成败
```

REPL 只做三件事（外加一句 EOF 提示）：校验 `protocol == 1`（不等就退出，别猜）、缩进打印
`frames`、把 `truncated`/`exact:false` **醒目打出来（不许静默）**；收到 EOF 报「进程已退出」。
（`stale` 是 §5.3 方案 B 的字段，**本设计不实现**，客户端不渲染它。）
leak 差分也在客户端（服务端无状态）：

```
tinyactor attach <socket-path> heap.objects --pid 7 --diff 5s   # 隔 5s 再采一次，打类型计数变化
```

**REPL 子命令就是用户的那张命令表**（每个都是上面方法的薄封装，没有服务端魔法）：

| 输入 | 发什么 | 打什么 |
|---|---|---|
| `ps [--state S] [--name SUBSTR] [--limit N]` | `proc.list`（流式：边翻边打，`?` 表同此文案） | 一行一个 actor：`pid/state/name/mbox/arena/heap`；`--name` 是字面子串，不是正则 |
| `where PID` | `proc.info` + `proc.stack` | 一次看完「状态 + 账 + 栈」（最常用的那条） |
| `dump [--limit N]` | `vm.dump` | 所有 pin 得住的 actor 的栈；`exact:false` 的标 `?` |
| `mem [--top N]` | `heap.stats` | 峰值 RSS + arena 汇总 + top actor |
| `mem PID [--diff 5s]` | `heap.objects`（`--diff` 时采两次） | 类型直方图；差分行标 `+`/`-`（`+412 × string`） |
| `oom` | `oom.last` | 最近一份 `'oom` 报告原文（多行照排） |
| `vm` | `vm.stats` | 计数一行行 |
| `flame cpu [5s] [--out DIR]` / `flame alloc [5s] [--out DIR] [--sample BYTES]` | `prof.status` → （未开则 `prof.start`，`--sample` 直传 `alloc_sample_bytes`）→ 等 5s → `prof.stop`（自己开的才关，`last_dump` 顺带取走结果；没带回结果才补一次 `prof.dump`） | top 10 栈（文字版火焰图）+ 文件路径 |
| `events on sched,gc` / `events off` / `events` | `trace.set`(首次) + `trace.groups` / `trace.status` | sink 目录 + 组位图 + dropped |
| `?` / `quit` | 本地 | 命令表 / 退出 |

**列宽与本地解析**：流式 `ps` 的表头只在第一页打一次，列宽跨页累积、只增不减 ⇒ 先打出的页
可能和更宽的后页不齐（不承诺跨页对齐，`ps_walk`）；人读模式不攒全量（30 万 actor 客户端
RSS ~4 MB，`test/run_inspect_client_tests.sh` 的 `ps-stream-200k` / `json-ps-stream-50k`）。
`--out` 的默认值与用户给的相对路径都按**客户端 cwd** 解析成绝对路径再发服务端
（`abs_path_dir` / `dir_flag`），客户端先 `mkdir_p`；REPL 一行按空白切分，不支持引号
（`tokens`）。

`flame` 只编排、不发明语义：**谁开的谁关**（`--profile`/USR2 已在采的进程，`flame` 只 dump 不 stop）；
判据只看 `prof.status` 的两个门 `cpu_armed`/`alloc_armed`（已开时还要读
`alloc_sample_bytes`）：`cpu_armed || alloc_armed` 就算已开、只 `prof.dump`；若请求的那一种恰好没武装（对 `--profile` 进程跑 `flame alloc`），**明确回一句**
「alloc 采样未武装（不能中途加开，需在非 `--profile` 的进程里由 `prof.start` 武装）」而不是静默空表；
文件名与服务端一致（`prof-<n>.{json,folded}` / `alloc-<n>.{json,folded}`），打完 top 再给一句
「open `alloc-1.json` at speedscope.app，或 `flamegraph.pl alloc-1.folded > alloc.svg`」。
`--out DIR` 的默认值与用户给的相对路径都按**客户端 cwd** 解析成绝对路径再发服务端
（`dir_flag` / `abs_path_dir`），客户端先 `mkdir_p`，服务端只 `stat`：目录不存在一律 `-32602`。

### 5.8 heap / oom / leak（内存维度）

**原则：不新造采集器。** runtime 已经有一份 per-actor heap 直方图（`gc_heap_report`）
和一份「一次进不去的拷贝」报告（`gc_copy_report`）。这一节只做两件事：把这两份从
**「只在死时、只到 stderr」**变成**活体可查 + 事后可查**，再补一份进程级内存账。

| 命令 | 做法 | 口径（实现者必读） |
|---|---|---|
| `heap.stats` | 按 §5.5 的槽分页扫 `procs[]`，汇总 `arena_sum`(∑`mem_size`)、`heap_used_sum`(∑`heap_ptr`)、`mbox_bytes_total`（与 `vm.stats` 同名同义；`mbox_bytes` 是原子的 ⇒ 这部分覆盖**所有** actor）。**四个汇总一律 `int64_t`** （1M × 2 KiB 就溢 `int`；`mbox_bytes` 原本就是 `atomic_int_fast64_t`）、RSS 用 `getrusage(RUSAGE_SELF)`；回 top-N（降序键：`arena`；`arena` 为 `null` 的排后面，那个子序列再按 `mbox_bytes` 降序） | 分块读 `procs[]`（≤64 槽/次，`vm_proc_scan`），但每个槽的 pid/state/wait_fd/mbox 元数据由 `vm_proc_meta` 在一次 `procs_lock` 临界区里读到底（`wait_lock` 只在 `WAIT_IO` 取、`mbox_lock` 每 actor 一次），不再每槽四对锁；**arena/heap_used 只能算 pin 住的那部分**（§5.5 字段可读性表）⇒ 必须回 `actors_measured`/`actors_total`，不许把不完整的总和当总数。**只有峰值 RSS**（`ru_maxrss`；macOS 是字节、Linux 是 KB，要归一）——没有「当前 RSS」就当 `null`，别瞎算 |
| `heap.objects` | 调 `heap_walk_hist`（从 `gc_heap_report` 里原样抽出的纯读 walker），回直方图 + top-N 对象（`type,size,offset,preview` ≤44 B，照 `HEAP_REPORT_PREVIEW`；预览长度**还要 clamp 到对象正文长度**（与 `gc_heap_report` 同口径：`heap_preview`（`gc.c:301-308`）只按调用方给的 `len` 取值、不核实它是不是正文长度）| **只在 §5.3 pin 住时调**（walker 前提=「arena 静止且完整」）。**有步数预算**：扫到 200k 对象或 8 MiB 就停，标 `truncated:true` —— 不许为了看一眼堆把别人的 `mbox_lock` 攒几百毫秒（§5.4 的锁粒度纪律） |
| `oom.last` | 在 `proc_oom_finish`（`scheduler.c:727`）里把 `crash_report_write`（`:736`）+ `gc_heap_report`（`:739`）的**同一份文本**也存进 `vm->oom_report`（8 KiB） | 一把专用 mutex（只有 'oom 路径与 inspect 读它，热路径零成本）；只留**最近一份**；写满 8 KiB 时**按行截**并标 `truncated`（不许截在报告半行里）；`ts_ms` 用**墙上钟**（`CLOCK_REALTIME`，事后 attach 的人看得懂）；`vm_free` 释放缓冲。`gc_copy_report` **不进**这个缓冲 —— 它只在 `ta_inline.h:926/930` 被调，两处紧接着 `ta_arena_fatal` → abort，没有「事后读」可言 |

### 5.8.1 分配归因：alloc profile（与 CPU 火焰图共用一套）

- **全仓只有一处 arena bump**：`ta_inline.h:1117` 的 `p->heap_ptr += size`
  （在 `proc_heap_alloc`，`ta_inline.h:1045`，`static inline`）。所以「按栈记字节」只在这一个点上
  插一次检查：**不碰解释器循环、不往 `HeapHeader` 塞 site id、不往 `Proc` 加计数器**（1M actor 下 0 额外内存）。
- **采样 = 跳档，不是计数器**：`b0 = before >> shift; b1 = after >> shift;`，`b1 > b0` 就是跳过了
  `b1-b0` 个 `2^shift` 字节的档，记一次样本、权重 `(b1-b0) << shift` 字节。`shift` 来自
  `vm->alloc_prof_shift`（**初值 0 = 关**；`prof.start` 带 `"alloc"` 才置档，缺省 262144 ⇒ 18）。
  档位怎么来：`alloc_sample_bytes` 先**四舍五入到最近的 2 的幂（halfway 向上）**，再夹到
  `shift ∈ [12, 24]`（4 KiB..16 MiB）——`lib/inspect.c` 的 `alloc_shift_round`，所以
  `6144 → 8192`、`1000 → 4096`、`1<<40 → 16 MiB`；`prof.start` 回包里的 `alloc_sample_bytes`
  就是这个夹完的真实值（`1 << shift`）。
  **没有 per-proc 计数器、没有随机数** —— 状态就是档位本身；大对象天然多记，不需要 Go 的
  `nextSample` 那套。调用点就一行：
  `int b = p->heap_ptr;`（`ta_inline.h:1116` 的 `ptr` 算完之后，**别调换顺序**）
  `p->heap_ptr += size; if (ta_alloc_prof_on()) alloc_prof_bump(p, b, p->heap_ptr);`
  （`size` 已过 `ta_heap_object_size` > 0，`ta_inline.h:1047` ⇒ `after > before` 恒成立；
  GC 压回发生在两次分配之间、不进这个窗口 —— §7-21）。
- **栈的新鲜度 = 与 CPU 采样同级，不是更准**：分配发生在跑这个 proc 的线程上，所以
  `vm_walk_stack(vm, p, frames, PROF_MAX_DEPTH)` 拿得到一条它自己的栈
  —— **例外**：spawn 时父线程把闭包深拷进**子** arena（`scheduler.c:441`/`:443` → `val.c:247` 的
  `proc_heap_alloc(np, …)`），此刻子还没建帧（`np->sp == 0`）⇒ walker 直接 `return 0`（`main.c:530-531`）。
  这种样本**丢弃、不记账**（照 `prof_collect` 的 `if (depth <= 0) return;`，`prof.c:220-221`），
  否则火焰图里会凭空多出一个空栈档位。
  另一面：walker 读的是
  **已发布的** `p->pc`/`p->base`（`main.c:533-535`），而解释器内建 opcode 里分配时（`op_cons`
  等只 `PUB_REGS()`，`vm.c:711-712`）这两个字段是上一处发布点的陈值（§2.3-1）。
  CPU 采样点恰恰在刚发布完的 TICK 上（`vm.c:431-437`）⇒ **两者同级，最多差 1 个 TICK**，
  叶帧可能偏 1 个 TICK（≤1000 **次控制转移**，`vm.c:324`；profile 开着时预算还会加 0..2047 抖动，
  `vm.c:329-332`），极端情况下叶帧是已经返回过的函数
  （walker 沿陈 `base` 走 cont 槽，fid 可能不准。⚠️ **先得补一个下界**：现码只查上界
  `if (base + nargs + 3 > live) break;`（`main.c:545`），而 `base` 从槽里 `val_get_int`
  取（`:548`，只做 48 位符号扩展）—— 陈 `base` 头一帧读到的可能是已弹出区的幽灵槽 ⇒ 负 `base`
  ⇒ 负数永远小于 `live`、`walk_slot`（`:525-526`）算出的地址跑到 `mem + mem_size` 之外（越界读）。
  所以 `:545` 改成 `if (base < 0 || base + nargs + 3 > live) break;`，
  `lisp_walk_stack` 也就必须进 §7-12(a) 的被改函数清单（+1 个下界检查）。
  **不能靠「每次分配都发布 pc/base」去修**：那是每个 opcode 写 3 个 int，违反 §2.3-1 的零成本前提。
  所以归因口径写死为**档位级**：定位到「哪条调用链在猛分配」，不要宣称精确到语句/事件。
  `lisp_walk_stack`（`main.c:529-551`）纯读、不分配 ⇒ 在分配器里调是重入安全的。
- **一张表，两个权重**：复用 CPU profiler 的 `ProfState`/`ProfEntry`（`prof.c:52-76`）。
  `ProfEntry` 加 `weight_bytes`/`samples_alloc`，`ProfState` 加 `total_bytes`/`total_alloc_samples`。
  `prof_collect_bytes`（新）与 `prof_collect`（`prof.c:213`）写同一张表、同一把 `ps->lock`。
- **一个渲染器**：`prof_write_folded`/`prof_write_json`（`prof.c:346`/`:274`）多带一个「取哪个权重」
  的参数 ⇒ 产出 `prof-<n>.{json,folded}`（CPU，权重 μs）与 `alloc-<n>.{json,folded}`（分配，权重 bytes）。
  **`alloc-<n>.json` 的 `unit` 必须写 `"none"`**（数值单位 = bytes）：现码
  `prof_write_json` 把 `"unit":"microseconds"` 与 `endValue = total_ns/1000` 写死了
  （`prof.c:303`/`:305`，folded 侧 `:359` 也是 `/1000`）⇒ weight 与 unit 参数化，照抄就会把
  1.31 GiB 当成 1.4 秒「时间」（单位全错）。`prof-<n>.json` 保持 `"microseconds"` + `total_ns/1000` 不变。
  `frames[0]` 是**叶帧**（`main.c:540` 的产出顺序），输出时才反转（现码注释自相矛盾：
  `prof.c:53` 说 root..leaf，`:310`/`:349` 说 leaf..root —— 复用前先写死叶帧在 `[0]`）。
- **VM 指针从哪来**：`proc_heap_alloc(Proc*, int)` 没有 `vm` 参数，`Proc` 里也没有回指；加一个是
  +8 B/proc（1M ⇒ +8 MB），被 §2.3-3 挡掉。用 `_Thread_local VM *ta_tls_vm`
  （先例：`scheduler.c:1213` 的 `tls_worker_slot`、`trace.c:110` 的 `tls_queue`），
  在 `run_proc`（`ta.h:828`）入口置一次。TLS 为 NULL（不在跑 proc 的线程）⇒ 不采样。
  **覆盖范围写清：所有 worker 线程上跑 proc 的分配，也就是 arena 的全部写者。**
- **热路径成本**：关着 = 一次 TLS 读 + 一次 relaxed load（`ta_alloc_prof_on`，与既有
  `prof_enabled`（`vm.c:22`）同款）；开着 = 每 `2^shift` 字节一次「走栈 + 哈希 + `ps->lock`（`trylock`，抢不到就丢）+ 表查找」
  （1 GiB 分配 ≈ 4096 次）。**有实测门**：1M actor 基准在 `shift=18` 下回归 ≤2%（场景 28），超了就调大默认档位。
- **口径：alloc_space（累计分配量），不是 inuse_space**。GC 压缩会让 `heap_ptr` 回落，
  跳档只算正向 ⇒ 同一段地址被反复分配会反复计入 —— 这正是「谁在猛分配」。活集看 `heap_used`/`gc_trigger`。
- ⚠️ **硬边界：小 actor 采不到样本（漏记，不是少记）。** GC 每轮把 `heap_ptr` 压回 live `L`，
  并把 `gc_trigger` 设成 `max(2L, 4096)`（`gc.c:249-251`；初值 0，`scheduler.c:375`）
  ⇒ 一个 epoch 内 `heap_ptr` 只在 `[L, 2L]` 里走。要跨过一个 `2^shift` 的档边界得
  **`2L > 2^shift`**：`shift=18` 时 **live ≲ 128 KiB 的 actor 一条样本都不会有**
  （1M 场景里正是这个量级，`arena` 才 1~1.3 KiB）。所以：
  `alloc_sample_bytes` 是**按被观测对象调的旋钮** —— 小堆 actor 要降到 4 KiB（`shift=12`，
  代价是每 4 KiB 一次走栈 + `ps->lock`）；默认 256 KiB 面向大堆。
  看小 actor 长没长，只能靠 `heap_used`/`gc_trigger`/`mem PID --diff`（那三个与采样无关）。
  文档、`describe` 的 summary、`prof.status` 的语义都要写明这条，否则「我开了 alloc 却空图」会被当 bug。
- **leak 判据因此变成可算的**：`alloc 在涨 + heap_used 不涨` = 垃圾造得多（看 GC 频率）；
  `两个都涨` = 活集在涨（真泄漏）⇒ 火焰图里那条（可能偏一两个帧的）调用链就是元凶；再配 `mem PID --diff 5s`
  （类型直方图差分）就能定位「涨的是哪种对象」。三个数一块看，就是 heap profile + 对象账的完整用法。
- **不在这个采样里的**：`mbox` fragment 是 malloc（`ta.h:324-328`）⇒ 不计入 alloc profile，
  但 `mbox_bytes` 有账（`heap.stats`）；C 回调窗口里的分配也采不到 —— `p->ccall != NULL &&
  !p->ccall->converge` 时 `proc_heap_alloc` 直接走 `callback_arena_alloc` 早退（`ta_inline.h:1056-1061`），
  `heap_ptr` 不动 ⇒ 跳档 0（`oom_scratch` 早退同款，§7-19）。文档与 `describe` 的 summary 都要写明，否则会误判「分配都去哪了」。

**已知缺口（P2 落地后实测确认，不是待修 bug）**：

- **`--profile` 与 SIGUSR2 那条老路下，alloc 图恒为空。** 两者走 `prof_arm(vm, base)`，
  只武装 `PROF_CPU`（`prof_arm_kinds(vm, base, PROF_CPU, 0)`）⇒ `alloc_prof_shift` 从头到尾是 0，
  一个分配样本都不采；`prof.dump {kinds:["alloc"]}` 会回 `-32602 "alloc sampling not armed"`
  （不会静默交一张空表）。这不是漏接线，是 `prof_arm` 的语义就「只开 CPU」（逐字节保住
  `--profile` 的旧输出）。**绕法**：在同一进程里要 alloc 图，只能走 inspect 的
  `prof.start {kinds:["alloc"], dir}`（正在 `--profile` 采着就先 `prof.stop` 把两个门拉回 0，
  否则 `-32000`）。

**为什么不做什么（写在这里防回头重提）**：

- **不往对象里塞 site id、不做「每个对象都有分配点」的精确归因**：那要破 `HeapHeader`
  （+4 B/对象）而且 semispace 下对象会移，不如按采样栈归因（本节上面）。
  **但分配采样本身要做** —— 它是 Tier 1，不是 Tier 2。
- **不给 `live` 这个字段**：`heap_ptr` 是「**上次 GC 以来**的 bump top」（`gc.c:346` 的措辞就是
  "heap since the last GC"），**含垃圾**；inspect 不触发 GC（那得让 owner 在安全点上做），
  所以只报 `heap_used`。要判断「长的是活集还是垃圾」看 `gc_pending`/`gc_trigger` 两个数
  （`proc.info` 已带，但同样只在 pin 住时可读），**文档与 `describe` 的 summary 都要写明**。
- **服务端不做快照差分状态**：`heap.objects` 只回当下分布，差分在客户端（`attach … --diff 5s`）。
  客户端两端都采到 exact（撞上 RUNNING 就隔 50ms 重采、有上限；仍 pin 不住就原样交付并
  醒目打 `! exact: false`，不许拿全 0 快照编「泄漏消失」）。
  分配归因（§5.8.1）已经把「哪条栈在漏」答了：差分给「哪种对象在涨」，火焰图给「谁分的」。

### 5.9 用户视角：attach 之后能干什么（样例）

这一节是**用户文档的写法**：我想知道什么 → 发什么 → 看到什么。所有输出都是 §5.5 的字段
经 REPL 排版后的人类可读形式（`--json` 时原样就是那个 JSON）：字段名不改，`null` 打 `-`，
`truncated`/`exact:false` 必须显式打出来（不许静默；`stale` 属方案 B、本设计不实现）。

**先按症状找第一条命令**：

| 我的症状 | 第一条命令 | 得到什么 |
|---|---|---|
| 服务不应答了 / 怀疑死锁 | `ps` → `dump` | 每个 actor 停在哪个函数；park 住的（`wait_recv`）给完整栈 |
| 有个 actor 像在空转（CPU 100%） | `flame cpu 5s` | 它自己那条栈占满整张图 |
| RSS 涨到 1.8 G，不知道是谁 | `mem` | 峰值 RSS + arena 总和 + top actor |
| 怀疑某个 actor 的堆炸了 | `mem <pid>` | 类型直方图 + 最大对象（堆大时会 `truncated true`） |
| 疑似内存泄漏 | `mem <pid> --diff 5s` + `flame alloc 5s` | 哪种对象在涨 + 哪条栈在分 |
| 已经 `'oom` 死过一个 actor | `oom` | 最近一份 `'oom` 现场（事后 attach 也行） |
| 想看上线的进程里的编排时序 | `events on sched,gc` | sink 文件 + 组位图 |

**例 1：卡住了，谁卡在哪**

```
$ tinyactor attach /tmp/ta.sock
tinyactor inspect · protocol 1 · runtime tinyactor 0.9.3 · pid 41233 · 4 workers
ta> ps
PID  STATE       NAME           MBLK / MB    ARENA     HEAP
2    wait_recv   main           0 / 0        1.0 MiB   6.1 KiB
9    wait_recv   worker_recv    3 / 1.4 KiB  1.2 MiB   412 KiB
11   running     -              0 / 0        -         -
18   wait_io     conn#2         0 / 0        -         -
ta> where 9
pid 9  worker_recv  state wait_recv  exact true
  arena 1.2 MiB   heap_used 412 KiB   gc_trigger 480 KiB   gc_pending true
  mbox 3 msgs / 1.4 KiB   recv_deadline_ms -   watchers [2]
  frames:
    worker_recv
    worker_recv>lambda#3
    main
```

`where` 一句话就能看出问题：9 号在等消息，而 `MBLK` 有 3 条没取 —— 多半是匹配写错了（§5.5 的
`mbox_count` 就是这个用途）。帧名来自 `.tabc` 的名字表（`vm_fn_name`，`src/vm.c:67`），**只有
函数名、没有源行号**（`walk_stack` 交出的是 `fn_id` 数组，`ta.h:842`）；名字表缺失（v1 模块）时
退化成 `fn#<id>`（`prof.c:246` 同款）。

**例 2：有个 actor 在空转**

```
ta> ps --state running
PID  STATE    NAME  MBLK / MB  ARENA  HEAP
11   running  -     0 / 0      -      -
ta> flame cpu 5s --out /tmp/ta-prof
sampling CPU for 5s …
files: /tmp/ta-prof/prof-1.json (2.4 KiB)  /tmp/ta-prof/prof-1.folded (1.8 KiB)
top stacks by time:
  97.4%  4.87s  main;lambda#2;collatz
   2.6%  0.13s  main;worker_recv;mbox.recv
open /tmp/ta-prof/prof-1.json at speedscope.app
```

`RUNNING` 的 actor 不给栈（§5.3：pin 不住），**但 CPU 采样看得到它** —— 采样点就在它自己的
切片边界上。`lambda#2` 占 97% 就是答案。

（**栈里的名字只有三种**：具名函数名、`父>lambda#<fid>` / `lambda#<fid>`（`main.c:629-633`/`:669`）、
名字表缺失时的 `fn#<fid>`（`prof.c:246`）—— 没有「函数名#序号」这种规则。`cache#7`/`conn#2` 那种
`#<pid>` 是**用户起的 actor 名**，只出现在 NAME 列，别混。）

**例 3：内存涨到 1.8 G，谁吃的**

```
ta> mem
peak_rss_bytes   1.83 GiB
arena_sum        1.42 GiB
heap_used_sum    640 MiB
mbox_bytes_total 112 KiB
actors_measured  998 / 1000
! actors_measured != actors_total — arena_sum / heap_used_sum 只覆盖 pin 得住的那部分
TOP actors:
PID  NAME         ARENA      HEAP_USED  MB
91   cache#7      62.0 MiB   58.3 MiB   0 B
9    worker_recv  1.2 MiB    412 KiB    1.4 KiB
```

`peak_rss_bytes` 是 `ru_maxrss`（峰值，不回落 —— 不代表此刻占用）；`arena_sum` 是**已测到的那部分**
actor 的 arena 之和（`actors_measured 998 / actors_total 1000`：2 个非 `wait_recv`/`dead` 的（`running` **或** `wait_io`）
读不到 ⇒ `arena`/`heap_used` 回 `null`，REPL 打 `-`，别把它当总数）。`heap_used` 是「上次 GC 以来的 bump top」，含垃圾（§5.8）。

**例 4：某个 actor 堆里到底是什么**

```
ta> mem 12
pid 12  json#12  exact true  total 4,233 objs / 5.8 MiB  (truncated false)
TYPE   OBJS    BYTES      AVG
string 4,201   5.8 MiB    1.4 KiB
pair   32      0.5 KiB    16 B
TOP objects
SIZE      TYPE  OFF       PREVIEW
4.0 MiB   string 0x8e100   "{\"items\":[{\"id\":1,\"name\":\"…"
```

`OFF` 是相对 arena 起点的偏移；`PREVIEW` 就是 `heap_preview` 的 44 字节（会转义，§5.5）。
**扫到 200k 对象或 8 MiB 就提前停**（不为了看一眼堆把别人卡住）⇒ 例 3 里 91 号那种 58 MiB 的堆
会打 `truncated true`，那时 `total_objs`/`by_type` 只是「扫到的那 8 MiB」，别当全量读；
看全量用 `proc.info` 的 `heap_used`，或者挑个小 actor 看形状。

**例 5：是不是在漏？谁在分？**

```
ta> mem 12 --diff 5s
sampling twice, 5s apart …
total_objs 4,233 → 25,904    +21,671
  +21,579 × string   +16.4 MiB
  +92     × pair
ta> where 12
pid 12  json#12  state wait_recv  exact true
  arena 24.0 MiB   heap_used 22.1 MiB   gc_trigger 44.2 MiB   gc_pending false
ta> flame alloc 5s --out /tmp/ta-prof
sampling 256 KiB bands for 5s …
files: /tmp/ta-prof/alloc-1.json (2.2 KiB)  /tmp/ta-prof/alloc-1.folded (2.1 KiB)
top stacks by bytes:
  97.0%  1.31 GiB  main;lambda#12;parse_json;read_entire_file
   3.0%  42.0 MiB  main;worker_recv
open /tmp/ta-prof/alloc-1.json at speedscope.app
```

**怎么判读**（这三个数一块看，就是 §5.8.1 说的 leak 判据）：

- `alloc` 在涨 + `heap_used` **也**在涨 ⇒ 活集在涨（真泄漏）：火焰图里那条
  `…;parse_json;read_entire_file` 链就是元凶（档位级归因：链可能偏一两个帧，见 §5.8.1）。
- `alloc` 在涨 + `heap_used` **不**涨 ⇒ 垃圾造得比 GC 快（看 `gc_pending true`）：调 GC 触发点，
  或者看是哪种对象被反复造 —— 但那就不是泄漏。
- 火焰图是 **alloc_space（累计分配量）**，不是此刻活着的字节：读它要看「谁在反复分配」，
  不要当 RSS 解释。
- **图是空的/只有很少样本**：默认采样档位是 256 KiB，而 GC 每轮把 `heap_ptr` 压回 live、
  触发点是 `2×live` ⇒ 堆只有几十 KiB 的小 actor 一辈子跨不过一个档（§7-25）。降档再采：
  `flame alloc 5s --sample 4096`（= `prof.start {kinds:["alloc"], alloc_sample_bytes:4096}`，
  代价是采样更密）。小 actor 看 `heap_used`/`mem PID --diff` 更直接。

**例 6：已经 `'oom` 死过一个 actor（事后才 attach）**

```
ta> oom
ts 2026-01-12T09:41:07.212Z   truncated false
** CRASH pid 91 (cache#7): 'oom
   at parse_json (fn 122)
   at main (fn 1)
tavm:   arena walk: 63.2 MiB in 51231 objects (heap since the last GC):
tavm:     string     63.2 MiB   51201 objs  avg 1294 B
tavm:     pair          0.5 KiB      30 objs  avg 16 B
tavm:     largest: string  4194304 B "{…"
… （报告原文；按行截断时 truncated true）
```

进程没退出（`'oom` 只死那一个 actor，§`docs/oom-isolation-design.md`），所以**事后 attach 仍然读得到**
—— 这就是把 `gc_heap_report` 的文本同时塞进 `vm->oom_report` 的理由（§5.5）。连续两次 `'oom`
只留最近一份；没人 `'oom` 过就是 `report: null`。

**例 7：打开事件流**

```
ta> events on sched,gc
sink   /tmp/ta-trace
groups sched|gc
dropped 0   bytes 0 B
ta> events
sink   /tmp/ta-trace
groups sched|gc
dropped 0   bytes 1.2 MiB
ta> events off
groups -
```

`sink` 行报的是目录；环文件是 `<sink>/trace-%06llu.bin`（从 `trace-000000.bin` 起，
`src/trace.c` 的 `rotate_file`），不是 `.log`。**活进程就能读**：文件头创建时立刻落盘，
首批记录也立刻落盘；之后写者线程按 `TRACE_FLUSH_NS=100 ms` 时间门 `fflush`：
长 burst 期间每 ≤100 ms 一次，最后一批在写者追平后门开时落盘（不再依赖后续事件），
闲着且没有待刷字节时零 syscall；只 `fflush` 不 `fsync`（显式 `trace.flush` 仍做
`fflush`+`fsync`，测试和关停用）。任意一条记录的滞后上界 ≈100 ms + 一轮 drain，
掉电最多丢最后 ~100 ms；撞上末尾半条记录时
`tools/trace_decode` 打 `truncated record at <pos>` 到 stderr、退出码仍是 0。
`test/inspect/driver.ta` 的 `trace-live` 验首批立刻可读，再验两件事：发一批后夹具不再
产事件，2 s 内文件必须继续变长且解码记录数增加（尾巴）；夹具持续造事件 6 s，2 s 内
文件必须开始增长（门宽）。把 `TRACE_FLUSH_NS` 放大到 10 s 两条都红。

**例 8：脚本里一次性问完（不进 REPL）**

```
$ tinyactor attach /tmp/ta.sock --json where 9 | jq -r '.result.stack.frames[0]'
worker_recv
$ tinyactor attach /tmp/ta.sock --json flame alloc 5s --out /tmp/ta-prof \
    | jq -r '.result.top.alloc[0] | "\(.pct)% \(.bytes) \(.stack)"'
97.0% 1406402560 main;lambda#12;parse_json;read_entire_file
$ echo "mem 91" | tinyactor attach /tmp/ta.sock      # 从标准输入喂命令
```

`--json` 的合成命令回一个包好的结构：`where` → `{result:{info,stack}}`、
`flame` → `{result:{files,top}}`、`mem --diff` → `{result:{before,after}}`；`ps` 例外：
它把 `proc.list` 的原始对象逐页拼进客户端信封
`{"id":2,"jsonrpc":"2.0","result":{"procs":[…],"truncated":bool}}`
（`id` = 命令的第一条请求，握手占 1 ⇒ 恒 2），边翻边打、不攒全量（30 万 actor RSS ~4 MB）。
其余单方法命令（`mem`/`oom`/`vm`/`events` 等）就是那个方法的原始响应，键按字典序输出。
**退出码**：成功 0，服务端回了 JSON-RPC error 1，连不上 socket / 握手失败 2（脚本里能直接 `if`）。
`--json ps` 的契约是 rc=0 ⇒ stdout 恰好一份合法 JSON；翻页中途失败时 rc≠0，
若已打过 ≥1 页则 stdout 是半截文档、原因在 stderr；`?`/`quit` 在 `--json` 下不打信封、
stdout 为空。

## 6. 验收场景（文件放 `test/inspect/`）

| # | 场景 | 期望 |
|---|---|---|
| 1 | 起服务、`describe` | `protocol == 1`，命令表含 §5.5 全部 P0 方法，每条带 `side` |
| 2 | 两个 actor 都 parked（一个 `recv()`、一个 `recv_after(60s)`），`proc.info` | 两个 pid 都出现，`state` 都是 `wait_recv`；前者 `recv_deadline_ms == -1`（disarmed），后者 `>= 0`（armed，`ta.h:383-388`） |
| 3 | `proc.stack` 对 `WAIT_RECV` 的 actor | `exact:true`，`frames[0]` 是它停住的函数名，≤64 帧，超了 `truncated:true` |
| 4 | `proc.stack` 对死循环 actor（RUNNING） | `exact:false`、`frames:[]`、`state:"running"`，**不卡住** |
| 5 | `proc.stack` 对停在 C 调用里的 actor | `state:"running"` + `claimed:true`；连采两次仍是这个形状 |
| 6 | `proc.stack` 对 `WAIT_IO` 的 actor（`proc.info` 拿 `wait_fd`） | `state:"wait_io"` + `wait_fd`（非 `null`），`proc.stack` 回 `exact:false`（P0 的已知限制，不是 bug） |
| 7 | **调度器全卡时的答话**（1 worker + 一个死循环 actor） | attach 上去全套命令都在 <100 ms 回 |
| 8 | **1M 个 `recv()` 等消息的 actor 场景**：`proc.list limit=10` | 响应 <100 ms，`next_offset` 非 `null`，**`truncated` 恒 `false`**（`proc.list` 不采栈，翻页只看 `next_offset`，§7-27）；服务线程不与调度器抢锁到卡死 |
| 9 | main 已死（批量标 DEAD，`scheduler.c:636-645`）后 `proc.list`/`vm.dump` | parked 的 actor **仍列出来**且 `state:"dead"`，仍能拿到它们的栈（这是最想看的时刻） |
| 10 | `inspect.name(pid,"acp_server")` | `proc.list`/`vm.dump` 的 `name` 字段有它；它崩溃时 CRASH 报告那行带名字（`crash_report_write` 加一个参数） |
| 11 | `inspect.name` 重复命名 / 超 32 B / 给不存在的 pid | 覆盖（旧串 free）/ 截断 / 返回 `-1` 且不影响别的；actor 死后条目被 free（长跑 lifetime spawn 表不涨） |
| 12 | `prof.start {dir}` → `prof.status` → `prof.stop` | 全程**不需要 `TA_PROF`/`--profile`/`SIGUSR2`**；`<dir>/prof-*.json` 出现；`prof.stop` 之后 stdout 与 stderr 都没有 `profiler:` 那一行（D9，即没调 `prof_finish`）；`prof.status` 里 `cpu_armed == false && alloc_armed == false` |
| 13 | 已有 profiler 时 `prof.start`（`--profile` / USR2 任一来源） | `-32000`，两个 profiler 不抢一份状态 |
| 14 | `trace.set {dir}` → `trace.groups {["sched"],on:true}` → 跑一会儿 → `trace.status` | `trace-*.bin` 能被 `tools/trace_decode` 解开；`groups:["bogus"]` → `-32602`；再 `trace.set` → `-32000` |
| 15 | 客户端半路断开（写一半就 close） | 服务线程不退出、不泄漏 fd，下一个连上照常 |
| 16 | 已有一个连接时第二个连上来 | 回 `-32000` 并 close，**不阻塞**第一个 |
| 17 | 超长行（>1 MiB）/ 无 `\n` 的垃圾 / 半条请求后 EOF | 分别是 `-32603`+断连 / 不崩 / 干净收尾；`EINTR` 不当 EOF |
| 18 | 进程退出时还挂着 attach | 正常退出路径：服务线程被 join，退出码不变；`_exit` 漏斗：客户端看到 EOF 并报「已退出」；`make test` 无 hanging |
| 19 | 1M actor（`test/run_1m_inspect.sh`） | 不命名时名字表 `proc_names==NULL`/`count==0`/`cap==0`（0 字节；pid 键开放寻址哈希，不是线性数组）；**每 `Proc` 字段数不变**，RSS 门照过 |
| 20 | `proc.stack` 对着大量 spawn-die 的进程狂刷 10 秒 | 无崩溃、无 ASan/TSan 报告（§5.4 的 pin 要证的就是这个） |
| 21 | 一个 actor 攒着 100k 个 pair + 一个 40 KB string，`heap.objects` | 直方图里 pair/string 的 objs 与 bytes 对得上；`top` 里有那个 string 且 `preview` 是它的前缀；`truncated:false` |
| 22 | 对 RUNNING（死循环）的 actor 调 `heap.objects` / `proc.info` | `exact:false`、`by_type:[]`，`arena`/`heap_used`/`gc_trigger` 是 `null`；不崩、不卡 |
| 23 | `'oom` **之后**才 attach，调 `oom.last` | 拿到当时那份报告（crash 行 + 栈 + `arena walk:` 直方图；报告里**没有** `mbox_bytes`）；连续两次 `'oom` 只留最近一份；没 `'oom` 过 → `{report:null}`；即使 `vm_run` 已收场（`scheduler.c:1460` 会把 `vm->stop` 清零、门失效）也读得到 —— `vm->stop != 0` 的收场窗口内只有 `describe`/`oom.last` 能答（白名单，§5.6） |
| 24 | 默认 64 MiB arena 里攒 >200k 个小对象（约 6–10 MB 堆）的 actor 跑 `heap.objects` | 撞对象预算就返回，`truncated:true`，<100 ms，服务线程与调度器都还活着（把 `TA_ACTOR_HEAP` 调**小**是反的：arena 小得装不下 200k 对象，两个预算都不命中） |
| 25 | leak 差分：actor 每轮 `recv` 后丢掉消息 vs 把消息 append 进自己的列表 | 前者两次 `heap.objects` 的 `total_objs` 平稳；后者 pair/string 计数明显上涨（差分看得见） |
| 26 | `heap.stats`（1M actor 场景） | 5 次中位数 <100 ms（优化后实测 ~38 ms；`vm_proc_meta` 单次 `procs_lock` 临界区 + 1×`mbox_lock`，只在 `WAIT_IO` 取 `wait_lock`）；`arena_sum`/`heap_used_sum` 只含 `actors_measured` 个（带 `actors_total`），`mbox_bytes_total` 覆盖全部；`peak_rss_bytes` 与 `ps` 的 RSS 同量级 |
| 27 | `flame alloc`：一个 actor 在循环里分配 200 MiB（`shift=18`） | 前提：**每个 GC epoch 的分配量 > 2^shift**（攒够再丢，或把 `alloc_sample_bytes` 降到 4096）—— 每轮只分 4 KiB 就丢的小 actor 恒 0 样本（§7-25）。满足前提时：`alloc-1.folded` 里出现那条分配栈；`total_bytes` ≈ 真实分配量 ± 一档（256 KiB）；`top.alloc[0].stack` 就是那条（档位级的）栈 |
| 28 | 采样开销门（1M actor 基准） | `shift=18` 开着跑 `run_1m_actor.sh`，相对关闭回归 **≤2%**（超了就调大默认档位；关闭时 `alloc_prof_bump` 调用数为 0） |
| 29 | `prof.start {kinds:["alloc"], dir}` → `prof.status` → `prof.stop` | `cpu_armed:false, alloc_armed:true`；只出 `alloc-*.{json,folded}` 不出 `prof-*`；`alloc_sample_bytes` 回夹完的真实值（`{65536}` → 65536，`{1000}` → 4096，`{1<<40}` → 16 MiB）；`prof.stop` 后 `alloc_armed:false`，`has_state:true`（没调 `prof_finish`，与场景 12 同理） |
| 30 | CPU 与分配都开：`kinds:["cpu","alloc"]` → `prof.dump` | 四个文件：`prof-<n>.{json,folded}` + `alloc-<n>.{json,folded}`，两种同一个 n；`top.cpu` 单位 µs、`top.alloc` 单位 bytes；两个 `pct` 各自在 0–100 内合计 ≤100 |
| 31 | 跑着 1M actor 的同时 `prof.dump`（服务线程持 `ps->lock` 拷表，§7-23） | 返回 ≤1 s；dump 完成后 `ps` 立即答（`ps->lock` 窗口只到拷表为止）；`prof.status` 仍正确；不崩不挂（TSan 不报） |

**实测（M3 / macOS，2026-06，负载机器）**

夹具：`test/run_1m_inspect.sh`（**opt-in**，`make test-1m-inspect`，不进 `make test`/CI）；
机器 Apple M3 / 16 GB / macOS 23.6.0（arm64），负载均值 3.0–7.6（**不安静** —— 噪声门打折看）；
每条时序 5 个样本的中位数（`TA_1M_REPEAT=5`；单次/3 次的首样本恒冷，不能当中位数）。
复现：`make test-1m-inspect`。

| # | 这一条实测到的 | 值（run1 / run2） | 门 | 结果 |
|---|---|---|---|---|
| 8 | `proc.list limit=10`（1M actor） | **0.068 / 0.231 ms**，`next_offset=10`，`truncated=false` | <100 ms | PASS |
| 19 | 名字表 / `Proc` 形状 / RSS | 抽样 1000 行 `name` 全 `null`（0 条名字，`proc_names==NULL`/`cap==0`）；字段数 **44**、`sizeof(Proc)`=336（base ↔ HEAD 相同）；RSS ≈1.02 GB（1022416 / 1023568 KB）；稳态 CPU 0.10% / 0.07% | RSS ≤1536 MiB；CPU <3.0% | PASS |
| 26 | `heap.stats {top:10}`（1M actor） | **38.7 ms**（5 次中位数，base 69 ms，−44%；另一负载档 38.2 vs 82.3 ms）；冷首样本 ~287 ms 不当中位数 | <100 ms | PASS（余量 >2×） |
| 28 | 采样开销（`shift=18` vs 关） | RSS **+0.13% / −0.29%**；CPU 0.10→0.13%、0.07→0.03%（在 10 ms 分辨率噪声底）；spawn ±40% 噪声（符号都翻） | 回归 ≤2% | **SKIP**（本机不安静，待安静机器重跑） |
| 31 | 1M actor 活着时 `prof.dump` | **0.282 / 0.309 ms**；2 个文件落盘（`alloc-3.json/folded`）；`top.alloc[0]=churn`；dump 后 `prof.status` 0.043–0.130 ms、`proc.list` 0.125–0.229 ms；两趟退出码 0 | ≤1 s | PASS（~3000×） |

- **26 已修**：`vm_proc_meta`（`src/api.c`）改成一次 `procs_lock` 临界区读到底，
  `wait_lock` 只在 `WAIT_IO` 取，`mbox_lock` 每 actor 一次；配合名字表哈希（未命名 0 字节），
  1M 中位数从 base 69 ms 降到 38.7 ms（`.pge/eval-p3-t8.md`）。冷首样本是首次摸 1 GB arena
  的缺页 + cache 冷，所以门按 5 次中位数。
- **28 还没有结论**：本机负载噪声（spawn ±40%）比要测的 2% 大两个数量级，脚本只能 SKIP ——
  要一台安静机器重跑 `make test-1m-inspect`。
- 口径提醒（D3）：`test/run_1m_actor.sh` 在 macOS 上跑不了（读 `/proc`，exit 2）；
  `run_1m_inspect.sh` 用 `ps` 取 RSS/CPU，所以场景 19/28 的数字与 Linux 门同义不同尺。

## 7. 边界条件与风险

1. **`proc_new` 的中间态**：`state=PROC_RUNNING`（`scheduler.c:358`）、入表（`:362-365`）都早于
   `proc_set_mem(p,NULL,0)`（`:369`）⇒ 读者能看到 `mem == NULL` 的 proc。走栈前必须判空
   （照 `prof_collect`，`prof.c:213-215`）。
2. **`proc.stack` 的口径**：slot 在但 `state=="dead"` → `state:"dead"` + 栈（§5.3），**不是**
   `-32602`；只有「槽为空」才是 `-32602`。客户端才不会把「刚死」和「从来没有过」混了。
3. **`vm->walk_stack` 钩子是镜像装的**（字段 `ta.h:620`；`main.c:685` 的
   `g_vm->walk_stack = lisp_walk_stack`，`main.c:645` 的 `install_frame_hooks` 装名字表）：
   没装钩子（v1 image）⇒ 栈空、`exact:false`、不报错（`vm.c:59-63`）。
4. **`fd` 的阻塞性**：`net.accept` 返回的是**非阻塞** fd（`lib/net.c:908`）。`inspect_c_serve`
   接管时 `fd_set_blocking` 把 fd 改回阻塞（服务线程按阻塞 `read` 的假设等），非阻塞 fd 的
   「暂无数据」路径不必要的复杂化；`serve_unix` 的监听 fd 用 `poll` 盯（macOS 上 `shutdown`
   叫不醒 `accept`，靠 50 ms `poll` 超时看 `stopping`）。
5. **`serve_unix` 的 accept 必须在服务线程里做**：在调用它的 worker 里 accept 会把一个
   worker 堵在 `do_ccall` 里，还让 `busy_workers > 0`，死锁判据（`scheduler.c` 的 `DEADLOCK_IDLE_MS` 空窗分支）就永远不报，
   `NWORKERS=1` 时整机假活（`socket`/`bind`/`listen` 非阻塞，就在 cfunc 里同步建好交给服务线程）。另：要 `unlink` 陈旧 socket；`sun_path` 满长提前报
   `ENAMETOOLONG`（macOS 104，`lib/net.c:139-145`）。
6. **服务线程不是池线程**（`tls_worker_slot == -1`，`scheduler.c:1213`）：退出漏斗不等它（§5.6）。
7. **行缓冲上限给死数**：1 MiB/行，超限回 `-32603` 并断该连接；`read()` 要处理 `EINTR` 与
   「一条请求跨多次 read」。
8. **`mbox_count` 不是原子字段**（`ta.h:331`，写者都在 `p->mbox_lock` 下；`mbox_bytes` 是原子的，
   `ta.h:336`）⇒ 读 `mbox_count` 要么在 `p->mbox_lock` 下，要么把该字段改成 `atomic_int`
   （不加字节）。不许无锁读。（已知的老违规：`ta_oom_report`（`ta_inline.h:348`）就是无锁读
   `p->mbox_count`，既有代码，不在本设计范围；新写的路径一律照本条。）
9. **`claimed` 的语义**：`Proc.owner` 是三态原子（`ta.h:366-374`：0 无人 / 1 有 worker 在跑 /
   -1 在跑且被唤醒过），**不是 worker 号**；而 `scheduler.c:1197-1200` 明写「没有 per-worker 可变态」
   ⇒ P0 只报 `claimed = (owner != 0)`，不报 worker 号（要报得新增 VM 级 `worker_cur_pid[]`
   + 认领/释放各一次原子写，那是新机制）。
10. **`inspect.name` 的内存归属**：`strdup` 的串在 `proc_die` 删条目时 free、`vm_free` 清表兜底；
    重复命名=覆盖并 free 旧串；长度上限 32 B（超长截断）；无此 pid → `-1` 静默忽略。
    名字表是**只存已命名项的 pid 键开放寻址哈希**（`proc_name_hash(pid)=pid*2654435761`，线性探测、
    前移删除；`src/api.c` 的 `vm_proc_name_set` / `vm_proc_name_clear`）—— 不许 `calloc(procs_cap, …)`
    （那是 8 MB）。未命名时 `proc_names==NULL`/`count==0`/`cap==0`（0 字节）；首次命名懒建 `cap=16`，
    `(count+1)*10 > cap*7` 翻倍；最后一个名字清掉即 `free` 表并归零。ABI 不动：复用 `ta.h` 的
    `proc_names/count/cap`，`TA_ABI_VERSION=12`（`ta.h:44`）。
    名字表**由 `procs_lock` 保护**：`proc.list`/`vm.dump`/`heap.stats` 已在同一个临界区里读名字
    （不额外上锁、不与「`procs_lock` → `mbox_lock`」的锁序打架），`proc_die` 删条目正好落在
    `:605-608` 那段持锁区。**崩溃报告那行也走这条路**：`crash_report_write` 的调点
        （`scheduler.c:656` 调点）在 `:661` 拿 `procs_lock` **之前**、无锁 —— 所以 `proc_die` 要在 `:656`
    之前先开一个 `procs_lock` 短临界区把名字拷进栈缓冲 `char name[33]`，`:656` 只吃这个缓冲
    （§5.6 的场景 10 靠它）；直接传 `vm_proc_name_get` 的裸指针就是 UAF + data race。
11. **不是快照**：`vm.dump` 跨多个 proc 读，中间有生灭；`next_offset` 分页也不是一致视图。
    文档与 `describe` 的 `summary` 都写「best-effort」。
12. **风险清单**：(a) 调度/分配/GC 的指令循环**不加分支**（§5.3 方案 B 被拒的理由），但被改的既有函数不止一个：
    `gc_heap_report`（抽 walker + 薄壳）、`lisp_walk_stack`（`main.c:545` **补 `base < 0` 下界**，
    §5.8.1 —— `vm.backtrace()`（`api.c:822-826`）今天就在非崩溃路径上走它，但那条路径的现场是新的；
    分配采样让它在**发布点已陈旧**的分配路径上被走，幽灵槽会读出负 `base`）、
    `crash_report_write`（+name 参数，场景 10）、
    `proc_oom_finish`（存 `oom_report`，§5.8）、`worker_loop` 顶部（消费 inspect 请求，照
    `scheduler.c:1304` 的 `prof_dump_req` 范式）、`proc_die`（删名字条目，§7-10）、
    `prof_dump_snapshot`（拆「锁内拷表 → 放锁写文件」，两个 writer 改吃 `(vm, ProfSnapshot*)`，§5.6）、
    `prof_finish`（`inspect_armed` 时跳过写文件与 stderr 摘要，§5.6）、`main.c:1001`（`prof_finish(g_vm)`
    之前调 `vm->inspect_stop_hook(g_vm)`，§5.6）、`vm_new`（`api.c:217-223` 那块加
    `pthread_mutex_init(&vm->oom_mutex, NULL)` + `vm_free` 里 destroy）、`TraceSink.file_bytes` 改原子（§5.5）
    ——都要跑满
    `make test` + `run_1m_actor.sh` + TSan 门；(b) 服务线程是新线程源，漏 join 会挂进程/TSan 报 leak（场景 18）；
    (c) attach 默认无认证，文档要写清「这不是能暴露到公网的东西」；
    (d) 走栈与 `procs_lock`/`mbox_lock` 的争用要在 1M actor 下实测（场景 8）。
13. **heap_ptr 不是 live 集**：它是「上次 GC 以来的 bump top」（`gc.c:346`），含垃圾。
    所以字段叫 `heap_used`，**不叫 `live`**；inspect 不触发 GC，拿不到「刚 GC 完的活集」就不报。
14. **arena walk 的完整性**：walker 遇到 `type` 越界或 `off+sz > heap_ptr` 就 `break`
    （`gc.c:321-325` 现有逻辑）⇒ 报告可能只数到一半；这种情况要标 `truncated:true`，
    **不能报错也不能当作“堆已经乱了”**。同一理由，`heap.objects` 也必须带步数预算（§5.8）。
15. **`oom.last` 的容量与时机**：8 KiB 上限，超出截断并标；写入点是 `proc_oom_finish` 里
    `gc_heap_report` 那几行**之前/同时**（旧 arena 还活着时）；一把专用 mutex（只有 'oom 与
    inspect 读它）；`vm_free` 释放缓冲；只文最近一份（不存历史）。
16. **`gc_trigger`/`gc_pending` 同样是 racy 的**：写者是 owner（分配/GC 路径）⇒ 同 §5.5 的
    字段可读性表：**只在 pin 住时报真值**，其余 `null`。别把它们当成“没改过就能读”。
17. **leak 的诚实边界**：归因是**采样栈**（§5.8.1），不是「每个对象带分配点」。所以能答
    「哪条栈在大批分配、占多少字节」，不能答「某个具体对象是谁分的」；`mbox` fragment 的 malloc 不在采样内（`ta.h:324-328`）。
18. **`ta_alloc_prof_on()` 里的 TLS**：`ta_tls_vm` 在 `run_proc` 入口置一次（不恢复，同一 VM）。
    非跑 proc 的线程（服务线程、poller、主线程直接调 API）读到 `NULL` ⇒ 不采样。这是**覆盖面声明**，
    不是 bug：arena 的唯一写者是 owner（**外加 spawn 时父线程把闭包深拷进子 arena，§5.8.1**），
    而 owner 一定在 `run_proc` 里。
19. **分配器里调 `alloc_prof_bump` 的重入性**：`lisp_walk_stack`（`main.c:529-551`）纯读、
    不分配 TA 堆；`ProfState` 是 malloc 的；`ps->lock` 在 `proc_heap_alloc` 内取、**不嵌套**
    `procs_lock`/`mbox_lock`/`wait_lock` 的需求 —— **`ps->lock` 不是叶子锁**：`proc_die` 在
    `procs_lock` 内（`scheduler.c:661`）构造 DOWN 值（`:686` → `down_msg_build`
    `val.c:141/156/164` → `proc_heap_alloc`）⇒ 分配采样器会**新增一条真实锁序边**
    `procs_lock → ps->lock`。因此 `alloc_prof_bump` **必须 `pthread_mutex_trylock`**：被占就整个
    丢掉这次样本（分配采样是档位级估计，丢了就丢了），绝不在持 `procs_lock` 时**等锁**（表项
    插入的 `realloc`/`malloc`，`prof.c:153-164`，与既有 `prof_collect` 同款，不新增承诺）⇒ 这条边
    永远不会被「等待」，`procs_lock`（热路径锁，`scheduler.c:362`、`runq_trydequeue`）不会被
    `ps->lock` 挂住。**分配采样**不与 `mbox_lock`/`wait_lock` 嵌套（`cfunc_recv_peek`
    确实在持 `mbox_lock` 时 `val_deep_copy`，`builtin.c:113` → `:129`，但 cfunc 窗口走 chunk arena，
    `ta_inline.h:1056-1061` 早退、到不了 bump 点）；**既有 CPU 采样路径会持 `mbox_lock` 等
    `ps->lock`**（`vm.c:200-201`），见 §7-23。
    `oom_scratch` 早退路径 `heap_ptr` 不变 ⇒ 跳档为 0，自然不计。
20. **一次分配跳多档**（>16 MiB 的大对象）：**只走一次栈**，权重取 `(b1-b0) << shift`，
    不做 `n` 次走栈。`b1-b0` 用 `int64_t` 算，别让移位溢出。
21. **采样窗口内 `heap_ptr` 只增，不需要负向分支**：`proc_gc_drain`（`ta_inline.h:1084`）与
    `gc_collect`（`:1098`）都在 bump 点（`:1116-1117`）**之前**跑完 ⇒ `b1 > b0` 恒成立。
    所以 `b` 必须取在 `:1116` 的 `ptr` 之后（§5.8.1），**不许提到函数入口** —— 提到入口会把
    GC 压回的那一整段算成一次 `(b1-b0) << shift` 的巨额假样本。
    同一段地址反复被分配会反复计入 —— 这是 alloc_space 的定义，不是重复计数。
22. **改档位的瞬间**：`alloc_prof_shift` 只在 `prof.start`（worker 认领请求后）与 `prof.stop`
    （服务线程，atomic store）里改，
    采样侧是 relaxed 读 ⇒ 改档那一刻最多多记/漏记一档，与既有 `prof_enabled`（`vm.c:22`）
    同一容忍度；`prof.status` 回的是夹过范围的真实值（场景 29）。
23. **`prof.dump`/`prof.stop` 的 `ps->lock` 窗口只剩拷表**（§5.6 把 `prof_dump_snapshot` 拆成
    「锁内拷表 → 放锁写文件」）。即使如此，等 `ps->lock` 的形状要写清：`vm.c:154`（`prof_yield`）与
    `:437`（TICK）**不在锁内**，但 `:200-201` 那两处 `prof_collect` **在 `p->mbox_lock` 内**
    （解锁在 `:234`；`builtin.c:62/64`、`:91/103`、`:113/115`）⇒ 残余窗口里 park 的 worker 持
    `mbox_lock` 等 `ps->lock`，`mbox_deliver`（`scheduler.c:189`）与 `proc_die` 持 `procs_lock`
    投 DOWN（`:661` → `:687`）跟着等，所以 `procs_lock` 可能被握到拷表结束（微秒级，不是写盘时长）。
    `ps->lock` 是叶锁（服务线程只取它，不取 `procs_lock`/`mbox_lock`）⇒ 不成环。
    分配采样不等（`alloc_prof_bump` 用 `trylock`，§7-19）。1M actor + 满载采样下实测这个窗口（场景 31）。
24. **`alloc_prof_shift` 是 VM 级、全进程一份**：没法按 actor 分别开。要按 actor 采样归因的话看
    `mem PID`（heap.objects）—— 采样是「谁在分」，直方图是「谁攒着」。
25. **小堆 actor 采不到样本（设计边界，不是 bug）**：GC epoch 内 `heap_ptr` 只在 `[L, 2L]` 走
    （`gc_trigger = max(2L, 4096)`，`gc.c:249-251`；`heap_ptr` 每次 GC 压回 live，`gc.c:219`）
    ⇒ 跨过一个 `2^shift` 档要求 `2L > 2^shift`。`shift=18` 时 **live ≲ 128 KiB 的 actor 恒 0 样本**；
    要采它们得把 `alloc_sample_bytes` 降到 4096（`shift=12`，live ≥ 2 KiB 才够）。文档、`describe`
    的 summary、`prof.status` 都要写这条 —— 否则「开了 alloc 拿到空的 folded」会被当 bug 报。

**实现后补记（P1 落地后回填；都是已知取舍，不是待修 bug）：**

26. **`proc.stack` 的 `exact:false` 与「空栈」在帧上不可分**：pin 不住（RUNNING / WAIT_IO / 复核失败）时
    `frames` 是空数组、`depth` 给真值、`state` 给真值；客户端要靠 `exact`/`state` 判断这条栈能不能信，不能靠
    `frames` 是否为空。另：纯 TA 自旋的 actor 在 TICK 之间 `owner == 0`，`claimed` 会采到 `false` ——
    `claimed` 的口径就是「采样瞬间 `Proc.owner != 0`」，不代表它没在跑。
27. **幽灵 `base` 的校验只堵负数**：`vm_proc_stack` 拒绝 `base < 0`，但一个落在 `[0, live)` 内的垃圾 `base`
    仍会被当成合法 base 走栈（结果标 `exact:false`）。更细的校验要在走栈路径加分支，按 §7「热路径零分支」不做。
    `vm.dump` 的 `truncated` 是双口径：**还有下一页**（`next_offset >= 0`）**或本页有 actor 的栈撞了 64 帧上限**；
    `proc.list` 的 `truncated` 恒为 `false`（它不采栈），翻页看 `next_offset`。
28. **`heap.objects` 的 `preview`** 把不可打印字节（含非 ASCII 的 UTF-8 多字节）逐字节压成 `.`，与字面 `.`
    不可分；`preview` 只是给人看的提示，不是数据。`actors_measured` 只数 pinned actor —— 看直方图必须同时看它。
29. **`proc.list` 扫空尾部是 O(procs_cap)**：`vm_proc_scan` 一次调用 = 一批 ≤ 64 槽（`VM_PROC_SCAN_BATCH`），
    调用方按 `next_offset` 翻到底；actor 很少时每次调用仍要把 `procs_cap`（默认 1 Mi）的空尾部按批进出锁走完
    （≈16k 次短临界区，10–30 ms 量级，持锁都是短临界区，不挡调度）。若出现轮询 `proc.list` 的 UI 再加高水位线。
30. **崩溃行里的 actor 名不过滤控制字符**：stderr 的 `** CRASH pid N (name): 'reason` 与 `oom.last.report`
    都原样带名字（名字来自程序自身的 `inspect.name` 调用，不是网络输入）；JSON 侧一律过同一个转义，协议不会被
    名字里的引号/换行打穿。`oom.last` 的 8 KiB 缓冲按**行边界**截、只留最近一份；`trace.set` 的参数校验先查
            「已有 sink」（-32000）再查目录（-32602）；拨组是一次原子写（增量拨组走 `trace.groups`）。

**实现后补记（P2 落地后回填；都是已知取舍，不是待修 bug）：**

31. **`prof.dump` 只有一个出口 `prof_dump_kinds`**：files 与 top 必须同源（同一个 `n`、同一份
    `prof_snapshot_take`、同一套分母），所以导出面上没有第二条「只渲染 top 不写文件」的路
    （`ta.h:1216-1223` 写死了）。代价：只想看 top 也得付写文件那步（每轮 2–4 个小文件，1M 下
    0.28 ms）；反过来说，若拆成两个入口，就得自己保证两次 take 之间表没变（多一份一致性负担）。
    `prof_snapshot_take` 是公开的（`prof.status` 与测试用），但它不写文件 ⇒ 拿它拼第二份输出
    是「绕过契约」，不是「第二条路」。
32. **`ProfState.inspect_armed` 让 `prof_finish` 收场不留痕**（`src/prof.c:92`；`prof_arm_kinds` 置 1、
    `prof_arm` 标回 0）：inspect 会话（哪怕只是 `prof.start`/`prof.stop` 跑过一轮）在进程退出时只
    清表释放，不写 `<dir>/prof-live.*`、不打那两行 `profiler:` 摘要 —— 否则 D9（inspect 不留痕）
    在退出那一刻失效（§5.6）。代价：多一个位要维护「谁是主人」（`prof_arm` 那一次标回 0），且它
    不在 `ta.h` 里（`ProfState` 私有，只有 `prof.c` 看得见）。验收口径：`--profile`/SIGUSR2 那条老路
    要「零变化」，但采样权重是墙上钟，**逐字节比对本来就不可能** ⇒ 判据是**归一化结构零 diff**
    （同层级/同函数名形状），再加 `src/prof.c`/`src/main.c` 对老路零改动。
33. **top 是文本契约**（`prof_dump_kinds` 的 `top` 参数），不是结构体数组：一行一条
    `<kind>\t<weight>\t<pct>\t<stack>\n`（`ta.h:1233-1246`），lib 只负责包成
    `{cpu:[{stack,weight_us,pct}],alloc:[{stack,bytes,pct}]}`。代价：改列/改分隔符就是改契约，
    测试要按文本钉；好处是 `ProfTopEntry` 那套结构不必在 ABI 上过一遍（真有人要结构化 top 再做）。
    装不下就停在最后一个完整行（不留半行）、权重 0 的不列。
34. **`prof.stop` 先收口槽里那份待认领的 `prof.start`**（`inspect_method_prof_stop`）：`prof.start` 是
    fire-and-forget（没有屏障，worker 最长 ~100 ms 后才在 `worker_loop` 顶部认领），只关两个门的话
    那次 start 会在 `prof.stop` 返回**之后**照旧生效 —— 客户端以为停了、进程却在采，再 start 还会被
    `-32000` 拒。所以 `atomic_exchange(&vm->inspect_prof_req, 0)` 写在「`vm->prof == NULL` → -32000」
    的判断**之前**，拿到就 free（所有权约定与 `src/api.c` 的 `vm_free` 同一处：槽里的请求归认领者，
    谁取出来谁 free）。代价：`prof.stop` 不能把「刚撤掉一次未生效 start」回成 `-32000`（客户端刚收到
    过 `armed:true`，回 `{armed:false}` 才是实话）⇒ 那一次走幂等分支、`last_dump` 原样回上一次的。
35. **`inspect_prof_consume` 里空 dir 的死分支删了**（`src/scheduler.c`）：`InspectProfReq.dir` 非空
    由投递方保证（`prof_dir_param` 的 `required` + `strdup`，`ta.h:1181`），认领侧再判一次
    `dir == NULL` / 空串就是永远不成立的防御，留着反而让人以为存在「带空 dir 的请求」。代价：契约
    从「两侧都判」变成「构造方判一次」，以后改投递路径的人得看到 `ta.h:1181` 那句注释。
36. **装不下的 params 键名整条 `-32602`**（`params_keys_fit`，派发层，判在「必须是空对象」之前）：
    handler 的 `params_find` 用定长键名缓冲，解不开的键会被当成「没这个字段」⇒ 可选参数静默取缺省、
    必填参数回一条指错方向的 `-32602`（`alloc_sample_bytes` 就踩过一次）。代价：每请求多一遍键名
    扫描（O(键数)），且文案是「键名读不懂」不是「你多给了个字段」；`INSPECT_PARAM_KEY_MAX` 就是那道限。
37. **`describe` 的可选数组写键后缀 `"kinds?":["string"]`**（不是 `"kinds":["string"]?` —— 那不是合法
    JSON）：可选标量照旧写类型后缀 `"limit":"int?"`，两种记法混着是因为后者表达不了「可选数组」。
    代价：读 `describe` 的客户端要认出两种写法；换来的是 `inspect_methods[].params` 每一行都能直接
    当 JSON 解析（`describe` 吐的就是它原文）。
38. **没有 `prof.start` 会话时（`--profile`/USR2 武装的进程）的口径**：`prof.status.out_base` 是 `null`、
    `alloc_sample_bytes` 是 `0`（不猜 `TA_PROF`；`out_base` 只记本次 inspect 会话的 `prof.start` 给的
    `base`，落过会话就是上次夹完的值）；`prof.dump`/`prof.stop` **必须传 `dir`**（`prof_used_dir`：`st->prof_dir == NULL` ⇒
    `"params.dir is required (no prof.start session; --profile process must pass dir)"`）；`kinds` 缺省
    `["cpu"]`（与 `prof.start` 同缺省）；要了没武装的 kind ⇒ `-32602 "cpu sampling not armed"` /
    `"alloc sampling not armed"`（不静默回空表）；已经停了再 `prof.stop` 幂等，**不发明**一个
    「已经停了 → -32000」的拒绝。代价：客户端得自己带 `dir`（服务端不猜 cwd、也不拿 `TA_PROF_REQ`
    顶）；好处是服务端没有「猜路径」分支 —— 写进别的目录比报错更难查。
39. **热路径成本实测**：关着 = 一次 TLS 读 + 一次 relaxed load + 一个分支（`ta_alloc_prof_on`，
    `ta.h:1196`；唯一调用点在 `ta_inline.h:1119` 的 bump 之后）；**stub 插桩测到关闭时
    `alloc_prof_bump` 调用数 = 0**、开着时 1M 场景 = 56860931 次。没有 per-proc 计数器、没有随机数
    （§5.8.1）。代价：热路径多一条分支与一个 TLS 槽；场景 28 的 2% 门在负载机器上还没结论（§6 实测表）。
40. **`lib/inspect.c` 是一个 ~3.3k 行的单 `.c`，不急着拆**：拆成多文件要把 `InspectState`、全部
    helper、`inspect_methods[]` 的可见性摆平（模块 = 一个文件，`docs/c-module.md` §1），现在只会把
    「一屏看完一个方法」变成「三处跳」。**门槛：>3.5k 行再谈**。也**不抽共享 C 测试头**（每个
    `test/inspect/*.c` 自带 mini 断言）：抽头就要维护那套断言 API，而每个夹具只有几十行。
41. **已知缺口的实测回填**（`test/run_1m_inspect.sh`）：
    - **D1 `heap.stats` 在 1M 的 52–69 ms 余量不足**已修（`vm_proc_meta` 单临界区 +
      名字表哈希，38.7 ms；`REPEAT=5` 取中位数，§6）。
    - **D3 `test/run_1m_actor.sh` 在 macOS 上跑不了**（读 `/proc`，exit 2）：`test/run_1m_inspect.sh`
      用 `ps` 复刻了它的稳态 RSS / CPU 两项口径（`make test-1m-inspect`，opt-in）。
        - **D5 采样可见性**：活集 ≲128 KiB 的 actor 在 `shift=18` 下**恒 0 样本**（§7-25 的边界，实测复现）
      —— 这正是 §6-27 那句前提的来源；要采它们只能把 `alloc_sample_bytes` 降到 4096。

**Phase 3 落地取舍（已知设计，不是待修 bug）：**

42. **目录由客户端建**（`events_setup` / `flame_go` 的 `fs.mkdir_p`，`tools/inspect_client.ta`）：
    服务端只 `stat` + `S_ISDIR`，不存在的 dir 一律 `-32602`。代价：从别的机器 attach 时要在
    *目标机*预先建目录，否则先建本地目录也没用；好处是服务端不替调用方写文件系统。
43. **名字表改 pid 开放寻址哈希**（§7-10）：未命名 0 字节，1M 命名/清表的代价从 706× 比值降到
    0.85×（`.pge/eval-p3-t8.md`）。代价：哈希常数与槽位进了白盒测试；ABI 不 bump（复用字段）。
44. **死锁判据从「2 拍 × 100 ms」语义改为「连续空窗 ≥200 ms」**（`DEADLOCK_IDLE_MS`，
    `src/scheduler.c`）：采到 runnable 或 waiting 就把空窗起点清掉（`busy_workers`/`rq_count`/`wait_count` 三个量，见 `scheduler.c` 的死锁分支）。代价：真死锁最多晚
    200 ms 报；换来的是唤醒交接那几毫秒的瞬态不再误杀测试驱动进程。
45. **trace 活进程可读靠 `fflush`，不 fsync**（`TRACE_FLUSH_NS=100 ms`，`src/trace.c` 的
    `drain_all`/`flush_buffers`；首批记录因 `last_flush_ns=0` 哨兵立刻落盘）：只写者线程碰
    `FILE*`；有未刷字节时按时间门刷（长 burst 每 ≤100 ms 一次，最后一批在写者追平后门开
    即刷），没有待刷字节时零 syscall。代价：掉电丢最后 ~100 ms；好处是生产者路径零额外
    I/O，显式 `trace.flush` 保留 fsync 供测试/关停用。
46. **`--json ps` 分片流式拼信封**（`ps_json_open/page/tail`，`tools/inspect_client.ta`）：
    每页对象即时序列化输出，30 万 actor 客户端 RSS ~4 MB。代价：中途失败时 stdout 是半截
    JSON，只有 rc=0 才承诺完整文档，`?`/`quit` 在 `--json` 下无输出；换来的是不再把集合攒进
    64 MiB actor arena（旧实现 ~2.5 万 actor 就 `'oom`）。
47. **`lib/json` 的已知性能缺口**：`try_parse` 是 O(n²)（实测 23 KB → 22 ms、117 KB → 859 ms，
    `.pge/review-phase3a.md`；`write` 也按 dict 顺序逐段拼，`lib/json.ta:783-877`）。当前上限是
    1000 行/页、单行 1 MiB，门内不构成瓶颈；真要做大批量脚本查询再换解析器，不为此改协议。

## 8. 决策清单对照

| 来源 | 条目 | 本设计 | 说明 |
|---|---|---|---|
| D1 | runtime 只出能力 | ✅ | §4 D1、§5.1 |
| D2 | `serve(fd)` + `serve_unix(path)` | ✅ | §5.2（fd 阻塞性与 accept 位置见 §7-4/5） |
| D3 | 传输中立、无认证 | ✅ | §4 D3、§7-12(c) |
| D4 | JSON-RPC 2.0 + describe + 分页 + 截断 + side | ✅（分页改成槽下标） | §5.5：`next_offset` 代替 `total`，避免 1M 槽的锁内全扫 |
| D5 | P0 = T0 + T1，T2 推迟 | ✅（T1 拆细） | `trace.set` 与 `trace.groups` 拆开，`on:false` 推迟 |
| D6 | 专用 pthread | ✅ | §4 D6、§5.1 |
| D7 | 永不 STW、best-effort | ✅（pin 论据重写） | §5.3/§5.4：只有 `WAIT_RECV`（mbox_lock pin）与表内 `DEAD`（procs_lock pin）走栈；`WAIT_IO`/`RUNNING` 只报元数据 |
| D8 | 名字由应用设 | ✅（存法改） | 只存已命名项的 pid 哈希（§5.2、§7-10） |
| D9 | trace 运行时武装、inspect 不留痕 | ✅（`prof.stop` 不调 `prof_finish`；`prof_finish` 见 `inspect_armed` 就只清表） | §5.5/§5.6：运行期与退出都不打 stdout/stderr、不落 `prof-live.*` |
| D10 | 客户端 `tinyactor attach` | ✅（镜像不入库 + `run_image`） | §5.7 |
| §8-1 | 活着的 actor 在现场 | ✅ | 场景 2–10 |
| §8-2 | 进程级内存账 | ✅ | 改成做了：`heap.stats`（§5.8）—— 峰值 RSS + 已测到的 arena 汇总 + mbox 总和 |
| §8-3 | mailbox / 等待关系的横向视角 | 🟡 partial | 给 `mbox_count`/`mbox_bytes`/`watchers`/`recv_deadline_ms`；「谁等谁」的图不上 |
| 新增（heap/oom/leak） | heap profile / `'oom` 事后现场 / leak 差分 | ✅ | §5.8：复用 `gc_heap_report` 的 walker + `oom.last` 缓冲 + 客户端差分 |
| D11 | 一切调试能力只一个入口；火焰图只一种输出 | ✅ | §5.7 子命令表 + §5.8.1 分配归因（与 CPU 同一个 `ProfState`、同一个渲染器）+ §5.9 样例 |
| 新增（alloc profile） | 按栈的分配归因（pprof 式 heap profile 的对应物） | ✅（不塞 site id） | §5.8.1：跳档采样在 `ta_inline.h:1117` 唯一 bump 点 + 与 CPU 采样同级新鲜度的栈（档位级归因，§7-25 的档位边界）；`gc.run` 仍推迟 |

## 9. 非目标

- 不做 MCP server、不做 HTTP 端点、不做认证/能力过滤（Tier 2 落地时才谈 serve 时能力闸）。
- 不做 STW / 全局暂停 / 一致性快照。
- 不做 eval、不做远程改状态（P0 只有只读 + 五条 mutating：`prof.start`/`prof.dump`/`prof.stop`/`trace.set`/`trace.groups`）。
- **不兼容 pprof 二进制格式**（输出只有 folded + speedscope json，`prof.c:31-32` 既有）；不做 per-object 的分配点标签（归因靠采样栈，§5.8.1）。
- 不做服务端 heap diff 状态（差分在客户端）、不替别的 actor 触发 GC（`gc.run`）、不做 inuse_space 采样（只报 alloc_space，活集看 `heap_used`）。
- 不改 `HeapHeader`，不往 `Proc` 加字段（heap 信息全靠抽出来的 arena walker）。
- 不让 runtime 决定 socket 路径/端口/权限。
- 不把 inspect 事件写进 trace，不新增 `TA_INSPECT` 之类的启动环境变量。
- `tavm` 不加 `attach` 子命令（对外只有 `tinyactor`）。