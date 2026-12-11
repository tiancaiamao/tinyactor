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
trace.set_sink(path, count, size)   # 托管文件环，count×size = 全进程总预算
trace.enable(selector) / disable(selector) / set(selectors) / is_enabled(selector)
trace.dropped() -> Int              # 队列满丢弃的累计条数
trace.flush()                       # 阻塞至队列排空 + fsync；测试断言与关停路径用
```

- **runtime 默认关**：打开是应用的决定。关闭时 hook 是一次 TLS 空判分支，
  写者线程不存在（`set_sink` 时 lazy spawn）。
- selector 语法与应用侧（ai6 `/set trace-events`）同一套：组名 + `组:事件`
  微调。runtime 事件两组：`sched`（SPAWN/SEND/DIE/RUN/PARK）、`gc`。
- 事件目录仍只增不改：`SPAWN(parent, child)` / `SEND(from, to)` /
  `DIE(pid, reason)` / `RUN(pid, dur_ns)` / `PARK(pid)` /
  `GC(pid, live_bytes, dur_ns)`。

## 形态

- **单写者线程 + 全进程一条文件环**（Erlang port 的忠实翻译：单点序列化
  在 C 层，不是 actor）。worker 在 TLS 批缓冲攒事件，批满 memcpy 进有界
  SPSC 队列；写者线程排空、写盘、管轮换。开销与 worker 数无关。
- **丢弃语义**：队列按**字节**限流（业务事件一条可到 KB 级）。满则丢弃并
  计数，写者恢复时先补一条 drop-marker 记录——丢点显式可见（对应 Erlang
  的 `{trace_status, dropping}`），不给热路径加锁。
- **文件格式**：每文件 64B 头（magic + 格式版本 + epoch/mono 时间锚点 +
  文件序号），记录为 `ts(8B) + kind(1B) + len(2B) + payload(len)` 信封。
  runtime 六类事件 payload 固定 12B（热路径零分配不变）；业务事件 payload
  是一个 JSON 对象（`{name, phase, cat, fields}`），解码器只认识信封，
  payload 对它不透明——解码器永远不为业务词汇改版。
- **`List(TraceEvent)` 不跨 C→TA 边界**：热路径红线，不变。

## 删除清单

`TA_TRACE=1` 环境变量、SIGUSR1 handler、atexit/vm_free 兜底 dump、
6.3 MiB per-worker RAM ring、seqlock 撕裂容忍、两趟快照、perfetto jsonl
dump 生成代码。API 是唯一入口，没有过渡层。

## 解码工具

`tools/trace_decode` 归 runtime（谁定义格式谁带解码器），输出逐条 jsonl
和 Perfetto 包装 JSON 两种形态。Perfetto 转换离线做，进程内不生成
Chrome trace。

## 应用侧（ai6）

- 业务事件（llm/tool/log/delta/actor_spawn 登记）经 TA→C external fn
  `emit` 进同一 sink；业务事件频率低（每 turn 几十条），TA 侧序列化
  JSON 一次的分配成本可接受。
- ai6 现有 trace 管线（jsonl 写入器、perfetto 分段重建、selector 解析、
  trace actor、spans 记账）删除，退化为无状态纯函数封装（span id 生成
  + 序列化 + emit）；parent 校验取消（perfetto 本就容忍孤儿事件）。
- `/set trace-events` 双层分发：runtime 组走本 API（**默认出厂关闭**，
  `/set` 随时开），业务组在 TA 侧 emit 封装过滤（C 层对业务 payload
  无知）。
- 测试确定性：external fn `trace.flush()` 阻塞队列排空 + fsync，仅测试
  断言前与 shutdown 调用；断言改走 `tools/trace_decode` 解码产物。
- 一进程 = 一 run（ai6 进程模型 I1/I7）：启动时 `set_sink(run_dir)` 一次，
  进程级 sink 天然满足每 run 一条文件环。详细使用设计见 ai 仓库
  `6/docs/design/observability.md`（PR tiancaiamao/ai#498）。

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
- 硬崩（abort 类）时已写入磁盘的部分天然保留——旧 RAM ring 全丢的问题
  消失；丢弃队列中未落盘的事件仍会丢（drop-marker 可见）。
- 单点序列化不解决事件乱序：到达序 ≠ 因果序（RUN 的 ts 记在 run 结束
  时刻），读侧按 ts 归并，诊断允许局部乱序。