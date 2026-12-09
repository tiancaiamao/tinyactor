# Flight recorder 设计（src/trace.c）

## 动机

「runtime 里发生了什么」此前没有出口：GC 停顿、调度片、消息流、崩溃只有
stderr 断面。flight recorder 是进程内环形缓冲，学 go tool trace 的思路——
观测设施必须默认便宜、常开不亏，出问题时事后拉出来看。

## 形态

- `TA_TRACE=1` 开启；每 worker 一条定长 SPSC ring（默认 6.3 MiB，满则
  覆盖，内存有界）。
- 事件目录（只增不改，消费脚本的契约）：
  `SPAWN(parent, child)` / `SEND(from, to)` / `DIE(pid, reason)` /
  `RUN(pid, dur_ns)` / `PARK(pid)` / `GC(pid, live_bytes, dur_ns)`。
- 记录路径无锁零分配：hook 经 `_Thread_local` ring 指针寻址，关闭时是
  一次空判分支。
- dump 为 perfetto jsonl（`TA_TRACE_DUMP_DIR/trace.jsonl`，无 dir 时
  stderr），与业务 trace（ai6）同一 viewer。
- 触发：`SIGUSR1`（handler 只置原子标志，worker_loop 顶部轮询，真正的
  dump 在正常上下文做）；进程退出时 vm_free / atexit 兜底落盘——flight
  recorder 的价值正在「事后」。

## 已知边界

- entry proc 的 spawn 发生在 worker 池启动之前，不记录。
- `abort()` 类硬崩（arena exhausted）进程直接死，atexit 不跑，无 dump。
- dump 与写并发靠 slot 世代号（seqlock）容忍撕裂：诊断采样允许丢点，
  不允许给热路径加锁。