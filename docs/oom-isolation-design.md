# Actor OOM 隔离 — arena 竭尽只死当前 actor

（设计 note，high level；机制细节以代码注释为准：`ta_inline.h` 的
`proc_oom_mark` / `proc_heap_alloc` / `proc_stack_reserve`、`src/gc.c` 的
`gc_collect_converge`、`src/vm.c` 的 `RELOAD_REGS` / `do_ccall` /
`do_cfunc_die`、`src/scheduler.c` 的 `proc_oom_finish`。）

## 问题

每个 actor 的堆是一块固定 reservation（`TA_ACTOR_HEAP`，cap 封顶），
live set 一旦超过 cap 就无处可落。此前所有竭尽位点走 `ta_arena_fatal`
→ `abort` 整个进程：一个 actor 写出 bug（无界累积、单对象超 arena）
就把同 VM 里的全部 actor 一起带走。对宿主场景（多 actor 服务）这是
放大器：故障域本应是一个 actor。

## 语义

arena 竭尽 = 当前 actor 以 `'oom` 崩溃，进程其余部分继续：

- 崩溃 actor 收到与 `'divzero` 同款的收场：真实栈的 crash 报告 +
  monitor 的 `down.Down(_, _, down.Other("oom"))` + 退役。
- 崩溃发生在 **main** 时 VM 退出码 1（main crashed），与其它 main
  崩溃一致；崩溃发生在子 actor 时进程正常存活。

## 机制（一句话版）

分配位点不再 abort，改为 `proc_oom_mark`（幂等标记 + arena 统计一行），
返回一个**恒可写**的落点让调用方写完 header/payload 无恙；解释器在下一
语句边界（`RELOAD_REGS` / reserve 位点）检测标记，调 `proc_oom_finish`：
打真实栈报告 → 释放旧 arena → 换 512B 空 arena → `proc_die('oom)`。
换新 arena 是必须的：`proc_die` 的 DOWN build 要在 p 堆上分配，满 arena
会递归 fatal。

三个竭尽位点：

1. **解释器堆分配**（`proc_heap_alloc`）：scratch 落点。mark 后跳过一切
   移动 GC（栈上已有指向 scratch 的 Val，realloc 会使其悬垂）。
2. **栈保留**（`proc_stack_reserve` 的 run_proc 位点）：返回 -1，边界收场；
   `proc_frame_init`（spawn 建帧等非运行上下文）保持 fatal。
3. **cfunc 收敛**（`gc_collect_converge`）：结果 Val 指向的 chunk 已释放，
   `do_ccall` 检查标记后丢弃结果走 `do_cfunc_die` 收口（不写栈）。

## 保持 fatal 的位点（故意不隔离）

arena 属主不是当前运行 proc 的语境：隔离 die 需要跨线程 / 半构造收场，
复杂度不成比例，另案处理——

- spawn 建帧 / 消息重排 / DOWN 预留（`scheduler.c` 的
  `proc_reserve_heap` 调用者）：发生在调度器上下文，受害者不是触发者。
- GC 内部不变量（converge promote、semispace malloc）：到不了这一步
  说明是 bug，不是负载。
- callback chunk 分配失败：窗口在 C 栈上，收口点在 do_ccall 已覆盖
  正常路径；chunk0 属调用方帧。

## 现场报告（autopsy）

崩溃报告原来只答「谁炸了」（pid + 栈），不答「这个 actor 手里攥着
什么」—— 而那才是 'oom 的成因。两处补上：

- **arena walk**（`gc_heap_report`，`src/gc.c`）：`proc_oom_finish` 在
  free 旧 arena 前线性扫一遍 `[0, heap_ptr)`，按 `HeapHeader->type`
  给出「每种类型多少字节 / 多少对象」+ 最大的几个对象（尺寸 + 正文
  前缀）。只读、不分配 —— 崩溃现场不能再分配，脚步进同 GC 扫描，任何
  一步看着不对就停。
- **邮箱记账**（`Proc.mbox_bytes`）：邮箱 fragment 是堆外 malloc，是
  唯一不受 arena cap 约束的成长路径，不记账就永远看不见。'oom 统计行
  现在带 `mailbox N msgs / M KiB`。
- **need**（统计行的 `need N B`）：触发这次竭尽的那一次请求有多少
  字节。`arena 40 KiB` 分不出「一次 40 MiB 的整块」和「第 2000 个
  24 B 的 pair」，这一个数就能 —— 位点说不清是多少时（越界断言一类）
  就不报，不编一个数出来。
- **copy tree / dedup / asked by**（`gc_copy_report`，`src/gc.c`）：一次
  「进不去的拷贝」的死者是刚 spawn 的空 arena actor，arena walk 无从
  下手 —— 要搬的那棵树还在父堆 / 堆外的分片里。就地量一遍它：总量 +
  类型分布、去重后还剩多少、最大的那个字符串/bytes + 正文前缀、以及
  **谁要的这次拷贝**（要方的 TA 栈帧，格式同 CRASH 报告）。
  实测价值（`ai serve` 起手一 spawn 就搬 31.1 MiB / 674k 堆对象）：光看
  `arena 0 KiB` 无从得知，这四行直接点名 —— `copy tree: 31.1 MiB in
  674532 objects (string 418892, pair 136633, tuple 118003, clos 1004)`、
  `copy tree dedup: 275.1 KiB in 6726 objects (x100.3 repeat)`、
  `copy asked by pid 0 at server.start (fn 827) <- serve_acp_socket`。
  一眼定性：一份 275 KiB 的 deps 被 1004 个嵌套闭包各抓一份 ——
    `val_deep_copy` 是树拷、不保共享 —— 于是乘成 31 MiB。这与「一坨
  31 MiB 的 payload」修法完全相反，而 `need` 那个数字分不出两者。
  `TA_COPY_SKETCH=1` 再往下剖一层：按孩子列字节数 + 类型名（只展开
  >8 KiB 的，90 行内），这才看得出 record 里**哪个字段**重 —— ai6 是
  `RealDeps[1] CtlDeps 1.4 MiB`、`RealDeps[11] commands.Deps 1.4 MiB`
  这种「ops 记录里又抓了整份 deps」的递归。默认关，报告要短。

不需要 Go 那种按分配点采样的 heap profile：arena 是每 actor 私有有
cap 的连续块 + 每对象自带 header，「谁炸的」cap 已指名 pid，「攥着
什么」全量扫一遍比采样准；按分配点标记要为每个对象多付一份成本，
换不来新信息。事后想在 TA 里自己写 watchdog（`actor.stats(pid)` 之类）
是另一个议题。

## 测试

`test/crash/arena-exhausted.ta`（main 撑爆 → rc 1）、
`arena-oversized.ta`（单对象超 cap，走收敛位点 → rc 1）、
`actor-oom-isolation.ta`（子 actor 撑爆，main + survivor 存活收 DOWN →
rc 0）、`oom-with-mailbox.ta`（邮箱塞满 200 条 1 KiB 再撑爆堆 →
报告同时给邮箱字节与 arena 直方图 → rc 0）、`oom-incoming-too-big.ta`
（spawn 的闭包预估超 cap → 空 arena 死者报 need + copy tree/dedup/
asked by，没有 arena walk → rc 134）、`oom-copy-immediates-free.ta`
（闭包只抓立即数：`need` 只算真占地的堆对象，不算立即数的空账 →
装得下 → rc 0）。语义变化：前两者的期望从 abort(134) 改为 'oom
crash。