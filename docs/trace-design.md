# Trace sink 设计（统一事件流，src/trace.c 重写）

取代旧的 flight recorder 设计（RAM ring + `TA_TRACE=1` + SIGUSR1 dump）。
形态参照 Erlang `trace_port(file, {wrap, ...})`：runtime 经专用写者线程把
事件流式落盘成文件环，不在内存攒未消费事件。

## 动机

旧 flight recorder 的出口是「事后 dump」：ring 只在进程内存里，应用拿不到
增量事件，时间线也无法与业务 trace 对齐。新设计把出口改成「流式 sink」，
并让业务事件与 runtime 事件**共用同一套机制**——一个进程一条事件流，
trace/log/metrics 统一为事件流的初衷在这里落地。

## API（唯一入口）

```
trace.set_sink(path, count, size)   # 托管文件环；count/size 可省（默认预算见实现），
                                    #   显式传参则 count×size = 全进程总预算
trace.enable(selector) / disable(selector) / set(selectors) / is_enabled(selector)
trace.dropped() -> Int              # 丢弃累计条数（队列满 + 单条超限两类）
trace.emit(payload_json)            # 业务事件入口（TA→C external fn）
trace.span(payload_json)            # business B/E; ring copy + append-only ledger
trace.flush()                       # 排空全部队列 + fsync；测试断言与关停路径用
```

- **runtime 默认关**：打开是应用的决定。关闭时 hook 是一次 TLS 空判分支，
  写者线程不存在（`set_sink` 时 lazy spawn）。
- selector 语法与应用侧（ai6 `/set trace-events`）同一套：组名或裸事件名
  （`log:*` 动态名同 ai6），无事件级微调语法。runtime 事件两组：
  `sched`（SPAWN/SEND/DIE/RUN/PARK）、`gc`——**组级开关**，裸事件名
  语法属应用侧业务事件，runtime 不提供事件级 selector。
- 事件目录仍只增不改：`SPAWN(parent, child)` / `SEND(from, to)` /
  `DIE(pid, reason)` / `RUN(pid, dur_ns)` / `PARK(pid)` /
  `GC(pid, live_bytes, dur_ns)`。

## 形态

- **单写者线程 + 全进程一条文件环**（Erlang port 的忠实翻译：单点序列化
  在 C 层，不是 actor）。emit 即 memcpy 进队列，**不做 TLS 批缓冲**——
  批栅栏在阻塞 worker（condvar/syscall）面前不可达，直推让
  「flush = 排空 + fsync」成为真确定性。拓扑是 MPSC（生产者是全部
  worker），实现取每 worker 一条有界 SPSC 队列、写者轮询，回避无锁
  MPSC 的复杂度；全局字节预算以原子计数判定，满则丢弃并计数，写者
  恢复时先补一条 drop-marker 记录——丢点显式可见（对应 Erlang 的
  `{trace_status, dropping}`），不给热路径加锁。单次 emit 热路径成本
  O(1)、与 worker 数无关；flush 是 O(worker 数)，仅测试/关停路径调用。
- **文件格式**：每文件自描述头（magic + 格式版本 + epoch/mono 时间锚点 +
  文件序号），记录为定长信封（时间戳 + kind + 长度字段）+ payload。
  runtime 六类事件 payload 定长（热路径零分配不变）；业务事件 payload
  是一个 JSON 对象（`{name, phase, cat, fields}`），解码器只认识信封，
  payload 对它不透明——解码器只依赖 payload 的固定形状
  （`{name, phase, cat, fields}`），不为业务词汇（具体 name/cat 取值）
  改版。信封宽度与超限策略
    （单条超过队列容量的记录整条丢弃并计数，计入 `dropped()`）由实现定，字节布局以
  `src/trace.c` 与 `tools/trace_decode` 为准。
- **span ledger**：B/E 业务事件（kind=9 `SPAN`）除写入有界环外，还复制进
  `trace-spans.bin`；该文件不轮转，长 run 环绕后仍保留完整层级。解码器
  按 `ts + payload` 去掉 ledger/ring 重复副本；Perfetto 输出里没有配对
  E 的收尾 B 保留为 `ph:"X"`（dur = 最后一条记录 ts − B ts，#662），
  没有配对 B 的 E 丢弃。
- **`List(TraceEvent)` 不跨 C→TA 边界**：热路径红线，不变。

## 删除清单

`TA_TRACE=1` 环境变量、SIGUSR1 handler、atexit/vm_free 兜底 dump、
6.3 MiB per-worker RAM ring、seqlock 撕裂容忍、两趟快照、perfetto jsonl
dump 生成代码。API 是唯一入口，没有过渡层。

## 解码工具

`tools/trace_decode` 归 runtime（谁定义格式谁带解码器），输出逐条 jsonl
和 Perfetto 包装 JSON 两种形态。Perfetto 转换离线做，进程内不生成
Chrome trace。解码器同时读环文件和 `trace-spans.bin`；JSONL 保留全部
不重复原始记录，Perfetto 只保留成对 span。

runtime 在 Perfetto 里不是一串点事件：`run` 输出为 `ph:"X"` 的持续块，
起点由记录的结束时刻回推 `ts - dur`（C 侧 RUN 记在调度片结束时）；
`spawn/send` instant 按 emission 顺序配对同一 actor 的下一次 `run`，
两者共享 `flow_ids`，在 UI 上形成 spawn/send → run 的调用箭头。
The decoder orders input files by modification time before this pairing; glob/argv order is not emission order after a ring wrap.
`park/die/gc` 保持 instant，按 actor tid 分道。runtime 组默认关，需应用显式开启。

## 应用侧（ai6）

- 业务事件（llm/tool/log/delta/actor_spawn 登记）经 TA→C external fn
  `emit` 进同一 sink；B/E span 走 `span`，额外进 append-only ledger。业务事件
  频率低（每 turn 几十条），TA 侧序列化 JSON 一次的分配成本可接受。Perfetto
  的配对检查放在离线 decoder：无配对 E 丢弃、无配对的收尾 B 保留为 X，
  避免 importer 因不完整层级报错；JSONL 仍保留原始记录。
- ai6 现有 trace 管线（jsonl 写入器、perfetto 分段重建、trace actor、
  spans 记账）删除——selector 解析仍在应用侧（config.ta）；模块退化为
  无状态纯函数封装（span id 生成 + 序列化 + emit）；配对检查由 decoder
  承担：无配对 E 丢弃、无配对的收尾 B 保留为 X（在途 span 不丢，
  importer 也不会因不完整层级报错）；JSONL 仍保留原始记录。
- `/set trace-events` 双层分发：runtime 组走本 API（**默认出厂关闭**，
  `/set` 随时开），业务组在 TA 侧 emit 封装过滤（C 层对业务 payload
  无知）。
- 测试确定性：external fn `trace.flush()` 阻塞队列排空 + fsync，仅测试
  断言前与 shutdown 调用；断言改走 `tools/trace_decode` 解码产物。
- 一进程 = 一 run（ai6 进程模型 I1/I7）：启动时 `set_sink(run_dir)`
  （默认预算）一次，进程级 sink 天然满足每 run 一条文件环。详细使用
  设计见 ai 仓库 `6/docs/design/observability.md`（PR tiancaiamao/ai#498）。

## 与 Erlang 的对照

- 抄的部分：`trace_port(file, {wrap, ...})` 的文件环与流式落盘；dropping
  语义；二进制记录 + 离线格式化（`dbg:format` 对应 `tools/trace_decode`）。
- 不抄的部分：tracer 进程 push 模型（TA 无 C→TA 廉价通道，且消息会淹
  邮箱）；`trace/3` 的进程/函数 + match spec 富模型（只需类别级开关）。
- 比 Erlang 更激进的一步：Erlang 的 trace 与 logger 是两套机制，我们把
  runtime 事件与业务事件统一为一套——依据是「本质都是事件流」与机制
  两端都归我们所有（Erlang 做不到后者，只能分两套）。

## 已知边界

- `set_sink`/`enable` 之前的事件不记录（默认关的直接后果；应用应在启动
  早期打开）。
- 硬崩（abort 类）或 `fatal()`→exit 路径下，已写入磁盘的部分天然保留
  （旧 RAM ring 全丢的问题消失），但队列中未落盘的事件**静默丢失、
  无 drop-marker**（marker 只覆盖队列满丢弃；这两种退出后写者线程
  也不存在了，atexit 兜底已删）——常态关闭靠显式 `flush()`。
- 单点序列化不解决事件乱序：RUN 的 ts 记在 run 结束时刻；decoder 输出 X
  时回推起点，并按 emission 顺序把 `spawn/send` 与后续 RUN 连成 flow，
  读侧最终按 ts 归并，诊断允许局部乱序。