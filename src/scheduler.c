/*
 * scheduler.c — process lifecycle, threads, run queue, mailbox
 *
 * Extracted from the original vm.c. All functions here were formerly
 * file-static in vm.c; they are now non-static and declared in ta.h.
 */

/*
 * Linux exposes fcntl()/O_NONBLOCK only under _POSIX_C_SOURCE with
 * -std=c99; macOS keeps BSD constants visible via _DARWIN_C_SOURCE.
 * _DEFAULT_SOURCE covers usleep(). Must precede any #include.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#define _DEFAULT_SOURCE /* expose POSIX usleep() under -std=c99 */

#include "ta.h"
#include "ta_inline.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h> /* sig_atomic_t: 信号→停机交接标志（g_signal_stop） */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h> /* clock_gettime: worker_loop 空转的死锁采样超时 */
#include <unistd.h>

/* Forward declaration for internal scheduler functions */
static void *io_poller_thread(void *arg);
static void defer_close_push(VM *vm, int fd);
static void defer_close_drain(VM *vm);
static int defer_queue_contains(VM *vm, int fd);
static void defer_close_drain_locked(VM *vm);

/* ================================================================
 * Message fragments
 *
 * A fragment is a single malloc'd block holding a serialized copy
 * of a message's heap object tree. Because it lives in malloc'd
 * memory (never inside a process's fromspace), the GC neither
 * scans nor moves it — this is what makes cross-process send safe
 * under threading without touching gc.c.
 *
 * Layout inside data[]: each heap object is placed at an 8-byte
 * aligned offset. All pointers in the copied tree are rewritten to
 * point WITHIN the fragment, so val_deep_copy() can later traverse
 * frag->root and rebuild the tree on the receiver's own heap.
 * ================================================================ */

#define FRAG_ALIGN8(x) (((x) + 7) & ~7)

/* Build a NaN-boxed pointer value (tag | low48 ptr). */
static inline Val frag_box_ptr(uint16_t tag, void *ptr) {
    return ((uint64_t)tag << 48) | ((uint64_t)(uintptr_t)ptr & 0x0000FFFFFFFFFFFFULL);
}

/* Copy a Val tree into fragment f's data[] (8-aligned placements).
 * Returns a new Val whose pointers address the fragment's data[]. */
typedef struct {
    int kind;
    Val value;
    void *dst;
} FragCopyTask;

#define FRAG_COPY_VALUE 0 /* 求值：拷 task.value 这个子值 */
#define FRAG_COPY_NODE 1  /* 装配：把已拷好的孩子填进 task.dst 这个容器 */

Val frag_copy(MsgFragment *f, Val root) {
    FragCopyTask *tasks = NULL;
    Val *results = NULL;
    int task_count = 0, task_cap = 0;
    int result_count = 0, result_cap = 0;

    TA_PUSH(tasks, task_count, task_cap, ((FragCopyTask){FRAG_COPY_VALUE, root, NULL}));
    while (task_count > 0) {
        FragCopyTask task = tasks[--task_count];
        Val v = task.value;
        uint16_t tag = val_tag(v);

        if (task.kind == FRAG_COPY_NODE) {
            /* 孩子已按构造顺序压在 results 上，倒序弹回同一个槽数组
             * （pair 是 car,cdr 两个字段，tuple/closure 是 slot[]/free[]）。 */
            void *dst = task.dst;
            if (tag == TAG_PAIR) {
                Val cdr = results[--result_count];
                Val car = results[--result_count];
                ((HeapPair *)dst)->car = car;
                ((HeapPair *)dst)->cdr = cdr;
            } else {
                Val *slots =
                    tag == TAG_TUPLE ? ((HeapTuple *)dst)->slot : ((HeapClosure *)dst)->free;
                int nk, raw;
                val_node_shape(NULL, v, &nk, &raw);
                for (int i = nk - 1; i >= 0; i--)
                    slots[i] = results[--result_count];
            }
            TA_PUSH(results, result_count, result_cap, frag_box_ptr(tag, dst));
            continue;
        }

        if (!val_is_heap(v)) { /* 立即数 */
            TA_PUSH(results, result_count, result_cap, v);
            continue;
        }
        /* 落一个同尺寸的骨架（结构字段照抄，孩子槽随后由装配任务填）。 */
        f->size = FRAG_ALIGN8(f->size);
        void *dst = f->data + f->size;
        int nk, raw;
        const Val *kids = val_node_shape(dst, v, &nk, &raw);
        f->size += raw;
        if (kids) {
            TA_PUSH(tasks, task_count, task_cap, ((FragCopyTask){FRAG_COPY_NODE, v, dst}));
            for (int i = nk - 1; i >= 0; i--)
                TA_PUSH(tasks, task_count, task_cap,
                        ((FragCopyTask){FRAG_COPY_VALUE, kids[i], NULL}));
            continue;
        }
        /* 原子对象：string/bytes 的正文随整块照抄一起过去；resource 的
         * payload 指针指向堆外，照抄即共享（归属也照抄，保持不变 —— 校验处
         * 已确认 == 发送方，入队成功后 mbox_deliver 再统一改写）。 */
        TA_PUSH(results, result_count, result_cap, frag_box_ptr(tag, dst));
    }
    Val result = results[0];
    free(tasks);
    free(results);
    return result;
}

/* ================================================================
 * Mailbox — fragment-based FIFO (thread-safe)
 * ================================================================ */

/* 唤醒（入队）的唯一入口。proc 可能正被某个 worker 持有 —— 它的 state 已
 * 被唤醒方改成 RUNNING，但那段 C 栈还没收尾（不能两个 worker 同时跑一个
 * proc，Proc.owner 注释里有崩溃现场）。
 *
 * 握手只有一个原子字段（见 Proc.owner 的三态注释）：无人持有就直接入队，
 * 有人持有就 CAS 1 -> -1 把「还要再跑一次」记在 owner 自己身上，持有者收尾
 * 时看到 -1 会入队。用 CAS 而不是「标志位 + 复查」，是因为任何「读一个字段
 * 再写另一个字段」的写法都有丢掉唤醒的交错（持有者刚 exchange 完标志、还没
 * 放开 owner 的那一拍），丢了就是 proc 永远睡着、请求挂死。 */
static void vm_wake_proc(VM *vm, Proc *p) {
    for (;;) {
        int v = atomic_load(&p->owner);
        if (v == 0) { /* 无人持有：直接入队 */
            runq_enqueue(vm, p->pid);
            return;
        }
        if (v < 0) { /* 已经有人挂了唤醒请求，持有者会入队一次 */
            return;
        }
        int expected = 1;
        if (atomic_compare_exchange_weak(&p->owner, &expected, -1)) {
            return;
        }
        /* CAS 失败说明持有者刚好放手了（或另一个唤醒方先挂了请求）——重读 */
    }
}

/* Serialize msg into a fresh fragment, append it to target's mailbox,
 * and wake the target if it is blocked on recv — all under the target's
 * mbox_lock so the WAIT_RECV->RUNNING transition + wake are atomic
 * w.r.t. concurrent senders. 入队本身经 vm_wake_proc：目标正被某个 worker
 * 跑时（state 已回到 RUNNING 但那段 C 栈还没收尾）只挂一个唤醒请求，由持有
 * 者发布 —— 「never two threads running the same proc」靠这一层 + 出队处的
 * CAS 认领，而不是靠这里的锁。 */
int mbox_deliver(VM *vm, Proc *sender, Proc *target, Val msg) {
    int has_res = 0;
    /* 分片布局用裸尺寸：min_object = 0，分片不是 GC 堆、没有 16 字节下限 */
    int need = val_tree_size(msg, 0, &has_res);
    /* 资源收口校验（docs/c-resource-design.md §4）：self-send / 非属主 /
     * 重复 payload / 无 proc 上下文（poller 线程）→ 违规：消息不入队、
     * 归属不动，返回 -1 由调用方映射成进程隔离错误（LB_SEND）。 */
    if (has_res && resource_send_check(msg, sender, target) != 0)
        return -1;
    MsgFragment *frag = (MsgFragment *)malloc(sizeof(MsgFragment) + need);
    if (!frag)
        return 0; /* OOM — message dropped */
    frag->next = NULL;
    frag->size = 0;
    frag->root = frag_copy(frag, msg);

    pthread_mutex_lock(&target->mbox_lock);
    if (atomic_load(&target->state) == PROC_DEAD) {
        pthread_mutex_unlock(&target->mbox_lock);
        free(frag);
        /* 归属留在发送方（§5.4）：发送方后续 GC / 死亡兑底释放 */
        return 0;
    }
    if (target->mbox_frag_tail)
        target->mbox_frag_tail->next = frag;
    else
        target->mbox_frag_head = frag;
    target->mbox_frag_tail = frag;
    target->mbox_count++;
    /* 邮箱字节记账（读者：'oom 报告，不加锁）。分片正文长度在 frag_copy 里
     * 累到 frag->size，这里加上分片头部就是这条消息的全部场外 Malloc。 */
    atomic_fetch_add_explicit(&target->mbox_bytes, (int64_t)(sizeof(MsgFragment) + frag->size),
                              memory_order_relaxed);
    if (has_res) {
        /* 归属移交（§4）三处改写之二：fragment 里每个副本 + 发送方自己
         * 堆里的旧 header（第三处在 spawn 路径）。入队后、唤醒前，在同一
         * 持锁内完成：接收方 pop/peek 拿同一把锁，happens-before 由 mutex
         * 保证；发送方自己堆此刻稳定（本函数不分配、不收集）。timer fire
         * 路径无资源（register 已拒）——即便走到这也已在校验处拦死。 */
        val_set_resource_owner(frag->root, target->pid);
        val_set_resource_owner(msg, target->pid);
    }
    if (atomic_load(&target->state) == PROC_WAIT_RECV) {
        atomic_store(&target->state, PROC_RUNNING);
        vm_wait_unregister(vm, target);
        vm_wake_proc(vm, target);
    }
    pthread_mutex_unlock(&target->mbox_lock);
    return 0;
}

/* 摘下邮箱第 idx 个 fragment（0 = 头；*调用方须已持 mbox_lock*）。三处
 * 摘头（pop / pop_cfunc / recv_commit）共用这一份指针手术：漏改 tail /
 * count / mbox_bytes 就是邮箱错乱，这种手术不该有第二份。 */
MsgFragment *mbox_detach_locked(Proc *p, int idx) {
    MsgFragment *prev = NULL;
    MsgFragment *frag = p->mbox_frag_head;
    for (int i = 0; i < idx && frag; i++) {
        prev = frag;
        frag = frag->next;
    }
    if (!frag)
        return NULL; /* idx 越界（邮箱已不一致）：不动账，交给调用方 */
    if (prev)
        prev->next = frag->next;
    else
        p->mbox_frag_head = frag->next;
    if (frag == p->mbox_frag_tail)
        p->mbox_frag_tail = prev; /* prev==NULL：邮箱空了 */
    p->mbox_count--;
    atomic_fetch_sub_explicit(&p->mbox_bytes, (int64_t)(sizeof(MsgFragment) + frag->size),
                              memory_order_relaxed);
    return frag;
}

static MsgFragment *mbox_detach_head(Proc *p) {
    pthread_mutex_lock(&p->mbox_lock);
    MsgFragment *frag = mbox_detach_locked(p, 0);
    pthread_mutex_unlock(&p->mbox_lock);
    return frag;
}

/* 丢弃邮箱里未投递的 fragment，先兑底释放其中的资源（§6.3）—— 归属是
 * 死者/被 teardown 者，没人再会 close 它们。proc_die 与 vm_free 共用。 */
void mbox_drain(Proc *p) {
    pthread_mutex_lock(&p->mbox_lock);
    MsgFragment *frag = p->mbox_frag_head;
    while (frag) {
        MsgFragment *next = frag->next;
        resource_release_tree(frag->root, p->pid);
        free(frag);
        frag = next;
    }
    p->mbox_frag_head = p->mbox_frag_tail = NULL;
    p->mbox_count = 0;
    atomic_store_explicit(&p->mbox_bytes, 0, memory_order_relaxed);
    pthread_mutex_unlock(&p->mbox_lock);
}

/* Detach the head fragment and rebuild its tree on p's own heap.
 * Caller guarantees p owns its execution context (no heap races). */
Val mbox_pop(Proc *p) {
    MsgFragment *frag = mbox_detach_head(p);

    /* The message may exceed the arena's free space, and the gate-closed
     * deep copy below cannot grow the arena — reserve first (gate is open
     * here, so growth is a safe collection). */
    OomCopy copy = {&frag->root, NULL, NULL}; /* sender 不在现场：分片只带值 */
    proc_reserve_heap(p, val_tree_size(frag->root, TA_HEAP_MIN_OBJECT, NULL), copy);
    Val v = val_deep_copy(p, p, frag->root, NULL); /* 校验已在入队时做过（§4） */
    free(frag);
    return v;
}

/* Same detach+copy, but for callers inside a ccall window: the chunk arena
 * owns the copy, so no reserve/collection may run here. do_ccall promotes
 * the returned Val into the heap when the callback returns. */
Val mbox_pop_cfunc(Proc *p) {
    MsgFragment *frag = mbox_detach_head(p);
    Val v = val_deep_copy(p, p, frag->root, NULL);
    free(frag);
    return v;
}

/* ================================================================
 * Run queue
 * ================================================================ */
void runq_enqueue(VM *vm, int pid) {
    pthread_mutex_lock(&vm->rq_lock);
    if (vm->rq_tail - vm->rq_head >= vm->rq_cap) {
        int new_cap = vm->rq_cap * 2;
        int *new_q = malloc(new_cap * sizeof(int));
        int count = vm->rq_tail - vm->rq_head;
        for (int i = 0; i < count; i++)
            new_q[i] = vm->runq[(vm->rq_head + i) % vm->rq_cap];
        free(vm->runq);
        vm->runq = new_q;
        vm->rq_cap = new_cap;
        vm->rq_head = 0;
        vm->rq_tail = count;
    }
    vm->runq[vm->rq_tail % vm->rq_cap] = pid;
    vm->rq_tail++;
    atomic_fetch_add(&vm->rq_count, 1);
    /* 只唤醒确实停在 rq_cond 上的 worker：无人在等时 signal 是空转（macOS 上
     * 仍是一次 psynch 系统调用）。rq_waiters 与等待侧同持 rq_lock 读写，
     * 等待侧「++ 后即释放锁进等待」与这里「持锁读」原子相对，无漏唤醒。 */
    if (vm->rq_waiters > 0)
        pthread_cond_signal(&vm->rq_cond);
    pthread_mutex_unlock(&vm->rq_lock);
}

int runq_trydequeue(VM *vm) {
    if (atomic_load(&vm->rq_count) == 0)
        return -1;
    pthread_mutex_lock(&vm->rq_lock);
    if (atomic_load(&vm->rq_count) == 0) {
        pthread_mutex_unlock(&vm->rq_lock);
        return -1;
    }
    int pid = vm->runq[vm->rq_head % vm->rq_cap];
    vm->rq_head++;
    atomic_fetch_sub(&vm->rq_count, 1);
    pthread_mutex_unlock(&vm->rq_lock);
    return pid;
}

/* ================================================================
 * Process lifecycle
 * ================================================================ */

/* 构造并**发布**一个新 Proc。
 *
 * 发布点 = 挂表（procs[pid] = p + procs_count++，procs_lock 下），它是
 * proc_new 的**最后**一步：挂表一经落笔，并发读者（vm_proc_meta /
 * vm_proc_stack / vm_proc_heap / vm_proc_scan）就能从表里拿到这个指针，
 * 所以在那之前全部字段必须已写完 —— atomic_init 的 mbox_bytes /
 * wait_deadline_ms / recv_deadline_ms、pthread_mutex_init 的 mbox_lock、
 * wait_fd / watchers 初值都在前面。在那之前 p 只有本函数持有，写它不需要锁。
 * 读者都在这把 procs_lock 下取指针 ⇒ 挂表的 unlock→lock 就是一条 hb 边，
 * 读者看到的永远是一个完整的 Proc。
 *
 * 挪到末尾后三处仍安全：
 *   • proc.send 到刚 spawn 的 pid：挂表没搬出 proc_new，所以父拿到返回的
 *     pid 时子必然已在表里，vm_proc_lookup 查得到。
 *   • 调度器拾取（runq_enqueue 按 pid 查表）：同理，入队时槽里一定有 p。
 *   • 读者：只读已发布字段的路径（state/mbox_bytes/两个 deadline/owner/
 *     mbox_count/watchers/名字）看到的都是终值；走堆走栈的路径（mem_size /
 *     heap_ptr / gc_* / sp / mem）另有 state 门 —— 只在 WAIT_RECV / DEAD 下读，
 *     而 state 只有当该进程真的被调度、跑到阻塞或死亡之后才会变成那两个值，
 *     所以调用方在 proc_new 之后补的堆与帧（proc_ensure_heap /
 *     proc_frame_init）也不落在读者窗口里。
 *
 * 旧顺序（先挂表 + procs_count++，解锁后再初始化上面那批字段）就是
 * 「先发布后初始化」：并发读者拿到半成品 —— TSAN 报 vm_proc_meta 读
 * mbox_bytes ↔ 此处 atomic_init 的 data race，语义上两个 deadline 还会瞬时
 * 读成 calloc 的 0 而不是 -1（本该无限期，读者看成立刻超时）。
 *
 * 顺序语义（不许动）：pid 仍由 next_pid 单调取号、永不复用 ⇒ procs_cap 门是
 * 唯一的失败路径，它在挂表**之前** abort，所以 proc_new 一旦返回指针就已经
 * 发布，没有「已发布但失败」的中间态。调用方（proc_spawn_begin）的失败回滚
 * 走 proc_die：同一把 procs_lock 下清槽 + procs_count--，再 active_procs--，
 * 与这里的 procs_count++ / active_procs++ 逐一对称。
 * procs_count++ 与 active_procs++ 的相对位置保持原样（都在挂表之后）。 */
Proc *proc_new(VM *vm) {
    Proc *p = calloc(1, sizeof(Proc)); /* 解释器恢复态（Proc 内联字段）也靠这条归零 */
    p->pid = atomic_fetch_add(&vm->next_pid, 1);

    /* procs[] is a fixed-size table indexed by pid, and pids are never
     * reused, so a program that spawns more than procs_cap processes over
     * its lifetime would index past the end of the table. Fail loudly here
     * instead of silently corrupting the heap next to it (issue #129: an
     * unbounded spawn chain overflowed procs[] and surfaced as SIGSEGV /
     * "gc: unknown heap type 0"). */
    if (p->pid >= vm->procs_cap) {
        fprintf(stderr,
                "fatal: process table exhausted (pid %d >= cap %d) — "
                "lifetime spawn count is bounded by MAX_PROCS (TA_MAX_PROCS)\n",
                p->pid, vm->procs_cap);
        fflush(stderr);
        abort();
    }

    atomic_store(&p->state, PROC_RUNNING);

    /* ---- 以下全是私有初始化（p 还没发布，读者看不到它）---- */

    /* execution context — heap lazily allocated on first use */
    proc_set_mem(p, NULL, 0);
    p->gc_to = NULL;
    p->heap_ptr = 0;
    p->sp = 0;
    p->stack_floor = 0;
    p->gc_pending = 0;
    p->gc_trigger = 0;
    p->gc_gate = 0;
    p->oom_dying = 0;
    p->oom_scratch = NULL;
    p->oom_scratch_cap = 0;
    /* chunk arena: opened per C call by do_ccall (Proc.ccall stays NULL here) */

    /* mailbox — fragment list (starts empty; calloc zeroed the rest) */
    p->mbox_frag_head = NULL;
    p->mbox_frag_tail = NULL;
    p->mbox_count = 0;
    atomic_init(&p->mbox_bytes, 0);
    pthread_mutex_init(&p->mbox_lock, NULL);

    /* I/O wait state: no fd and no deadline until vm_watch_fd() sets one */
    p->wait_fd = -1;
    atomic_init(&p->wait_deadline_ms, -1);
    atomic_init(&p->recv_deadline_ms, -1);

    /* watchers — lazily allocated (NULL, 0) */
    p->watcher_cap = 0;
    p->watchers = NULL;
    p->watcher_refs = NULL;

    /* ---- 发布点（见函数头）：这一步之后 p 对所有并发读者可见 ----
     * procs[] is pre-allocated to procs_cap — never realloc'd; the pid
     * bound above is what keeps the index inside it */
    pthread_mutex_lock(&vm->procs_lock);
    vm->procs[p->pid] = p;
    vm->procs_count++;
    pthread_mutex_unlock(&vm->procs_lock);
    atomic_fetch_add(&vm->active_procs, 1);

    return p;
}

/* 建帧（spawn 与 entry 两条创建路径共用）：物化首帧帧头（fn 槽 + 实参
 * nil + cont 区 3 nil），floor 记 1+maxd 覆盖 body 的 RESERVE + 求值峰值，
 * 并把首跑恢复点直接发布进 Proc —— run_proc 因此只剩「恢复」一条路径，
 * 不再区分首跑/唤醒。fn 槽先压：fnval 此刻可能只被 C 变量持有，
 * reserve 可能 GC（根集 = 栈），先发布成根，reserve 后再补
 * 实参/cont 区 nil（不再分配）。entry 传 fnval = nil，布局与被调帧同形
 * （对齐被调帧布局、避免陈旧堆指针进根集）。 */
void proc_frame_init(VM *vm, Proc *p, int fnid, Val fnval) {
    long npre = 4 + vm->fn_args[fnid];
    proc_push(p, fnval); /* fn 槽（slot 0，base = 0） */
    proc_stack_reserve(p, -(int)(1 + vm->fn_maxd[fnid]),
                       0); /* 非 run_proc 语境：竭尽 abort（ta_inline.h） */
    for (long k = 1; k < npre; k++)
        proc_push(p, val_nil());
    p->base = 0;
    p->pc = (int)vm->fn_entry[fnid];
    p->cbase = p->pc; /* JIF/JUMP 目标 = fn 内相对偏移 + cbase */
    /* sp 不需发布：proc_push 已把 p->sp 维护成首跑的栈深（= 恢复点） */
}

/* spawn 的共用前半程（字节码与原生后端同一条路径）：从闭包值取入口 fnid、
 * 建子 proc、把闭包整体深拷进子堆、再移交资源归属。
 *
 * 子到此**未建帧、未入队** —— 帧的形状是后端的（字节码 vm->fn_entry，原生
 * rt_resume），由调用方铺好帧再 enqueue；spawn 的语义因此只有一份。
 * 返回 0 时 out_* 有效；返回 -1 = 收口违规（docs/c-resource-design.md §4：
 * 闭包捕获了非属主资源，或同一资源捕获两次）—— 子已 proc_die、从未入队，
 * 按正常退出静默收场，报告由调用方按自己的协议出（crash 报告归真凶：父）。 */
int proc_spawn_begin(VM *vm, Proc *parent, Val clos, Proc **out_np, Val *out_owned, int *out_fid) {
    long fid = val_closure_entry(clos);
    if (fid < 0)
        fatal("spawn on non-closure");
    Proc *np = proc_new(vm);
    if (!np)
        fatal("proc_new failed");
    proc_ensure_heap(np);
    /* 闭包整体深拷入子堆：子绝不持父堆指针（父可独立 GC/死）。
     * 先 reserve：新 arena 很小，关门拷贝不能增长它。 */
    OomCopy copy = {&clos, vm, parent};
    proc_reserve_heap(np, val_tree_size(clos, TA_HEAP_MIN_OBJECT, NULL), copy);
    int res_err = 0;
    Val owned = val_deep_copy(parent, np, clos, &res_err);
    if (res_err) {
        proc_die(vm, np, val_nil());
        return -1;
    }
    /* 归属移交（§4）三处改写之三：父堆旧 header 改成子 pid —— 子堆副本
     * 在深拷时已写成子 pid。此刻深拷刚结束、子未入队：两个堆都不会移动，
     * 改写地址稳定，也无并发可见性。 */
    val_set_resource_owner(clos, np->pid);
    *out_np = np;
    *out_owned = owned;
    *out_fid = (int)fid;
    return 0;
}

/* proc_free is provided externally or in vm_free implementation */

/* ---- 收场（退出）：唯一决策点 ---------------------------------------------
 *
 * MT 硬点 c（退出语义统一）：「谁决定结束」只能有一处。满足收场条件的任一
 * worker（worker_loop）、无活进程的 proc_die、宿主收尾的 vm_threads_stop，
 * 都调这个函数 —— 别处不再各自写 vm->stop。它做三件事：
 *
 *   置 stop      —— worker 每轮开头读它、退出（不必自己判收场）；
 *   broadcast    —— 唤醒所有阻塞在 rq_cond 上的 worker（单 worker 下无人
 *                   在等，退化为空操作）；
 *   wake poller  —— 唤醒可能阻塞在 poll() 的 io poller，让它看到 stop 退出，
 *                   不再往已收场的 runq 里投唤醒。
 *
 * 广播不持 rq_lock（与 proc_die 老路径一致）：等的一方回循环顶重读谓词，
 * 且 timedwait 有 100ms 兜底，漏一次广播最多多等一拍，不会挂死。 */
void vm_request_stop(VM *vm) {
    atomic_store(&vm->stop, 1);
    pthread_cond_broadcast(&vm->rq_cond);
    vm_wake_poller(vm);
}

/* ---- 信号 → 停机的交接（issue #624）-------------------------------------
 *
 * g_signal_stop 是「不引入模块级可变全局」规则的唯一例外，且此例外不可避免：
 * 信号处理器拿不到任何上下文——VM 指针（宿主的 g_vm）在 wasm 重入的
 * run_reset 窗口里可能正被 vm_free，连读都不安全；要把「有信号」这个事实
 * 带到正常线程，除了一个标志位别无载体。
 *
 * 为什么标志不用 atomic_int（比如直接 atomic_store(&vm->stop, 1)）：atomic
 * 内建并不保证 async-signal-safe。TSAN/ASAN 等插桩会为每次原子操作进运行
 * 时并抢全局锁——实测（#624 事故栈）：SIGINT 打进宿主 handler 后，
 * atomic_store 被 TSAN 插桩拦截去抢 SlotLock，而那把锁正被被信号打断的
 * worker 持有 → handler 递归抢锁永不返回，进程烧 479% CPU 挂死 50+ 分钟。
 * volatile sig_atomic_t 是 C 标准钦定的 signal-safe 访问；但 TSAN 同样会
 * 插桩普通的（volatile）内存访问——所以 handler 直调的 vm_signal_mark /
 * vm_wake_poller 挂 no_sanitize("thread")，信号上下文里不留任何会进运行时
 * 抢锁的访问。
 *
 * 生命周期是单调的 0→1：首个信号必然终结整轮 run（stop → worker 全退 →
 * 宿主收尾），所以消费者只读（vm_signal_pending，多线程并发读无竞争），
 * 不在热路径上读-清竞争谁先抢到；唯一清零点是无任何并发的 run_reset
 * （vm_signal_reset，兼收 wasm 重入窗口里到达的信号——旧代码在 g_vm 为
 * NULL 的窗口里同样丢弃）。
 *
 * 写决策（置 stop + 广播 + 叫醒 poller）仍只在 vm_request_stop 一处：
 * worker_loop / io_poller_thread 看到 pending 后调它。
 *
 * 观测延迟：忙 worker 在每轮循环顶看到（一次执行片之内）；空闲 worker 靠
 * 100ms timedwait 兜底；全员阻塞在 poll/recv 的长驻程序由宿主 handler 顺带
 * 往 wake pipe write 一字节即时叫醒 poller，poller 循环顶看 pending → 即时。 */
static volatile sig_atomic_t g_signal_stop;

__attribute__((no_sanitize("thread"))) void vm_signal_mark(void) { g_signal_stop = 1; }

void vm_signal_reset(void) { g_signal_stop = 0; }

int vm_signal_pending(void) { return (int)g_signal_stop; }

/* ---- 崩溃报告：栈上拼缓冲，一次 write() 出站（issue #630）--------------
 * 一条报告以前拆成 5+ 次 fprintf(stderr,...)：stdio 的 FILE 锁只保证
 * 单次调用原子，两次调用之间别的 worker 的报告可以插进来，把行结构
 * 打烂（TSAN CI 首跑 car-cdr-nil-crash 假红即此——不是 TSAN 竞态，是
 * 真实输出并发 bug，多 worker 下复现率 ~10%）。现在在栈缓冲里拼出
 * 完整报告再一次 write(2)：对管道，≤PIPE_BUF 的单次 write 由 POSIX
 * 保证不穿插；对普通文件（测试重定向 stderr 的形态），共享偏移量的
 * 单次 write 天然整块落盘。报告文本与旧实现逐字节一致；唯一的例外是
 * 深栈超长时按整帧截断（叶子优先保留、根帧信息量最低）并补一行
 * "   ..."，64 帧上限本身不变——截断只会发生在 64 帧 × 超长帧名
 * 同时出现时，正常报告永远走不到。
 * proc_die 与 proc_oom_finish 共用（两处原本各抄一份 fprintf 序列）。 */
/* snprintf 返回「想写的长度」——超长内容会让 n 越过缓冲，必须每步夹回
 * cap-1，否则后续 cap - n 会下溢成巨值。 */
static inline int crash_buf_clamp(int n, size_t cap) {
    return (n < 0 || (size_t)n >= cap) ? (int)cap - 1 : n;
}

/* name 为 NULL/空串 = 未命名 actor，报告与旧格式逐字节一致；有名字时插在
 * pid 后面（`** CRASH pid 7 (worker): 'divzero`），"CRASH pid" 与 "'<reason>"
 * 两个既有子串不变 —— 依赖它们的测试与日志解析不受影响。名字由调用方拷进
 * 栈缓冲后再传进来（§7-10：裸指针出不了 procs_lock 临界区）。
 * capture != 0 时同一份字节也追进 vm->oom_report（'oom 隔离收场用，
 * §5.8）；stderr 那份不变 —— 只是多看一眼同一块 buf，不重新格式化。 */
static void crash_report_write(VM *vm, int pid, const char *name, Val reason, const int *frames,
                               int depth, int capture) {
    char buf[4096];
    size_t cap = sizeof buf;
    int n = (name && *name)
                ? crash_buf_clamp(snprintf(buf, cap, "** CRASH pid %d (%s): '", pid, name), cap)
                : crash_buf_clamp(snprintf(buf, cap, "** CRASH pid %d: '", pid), cap);
    if (val_is_symbol(reason)) {
        const char *rname = vm_symbol_name(vm, val_get_symbol(reason));
        n = crash_buf_clamp(n + snprintf(buf + n, cap - (size_t)n, "%s", rname ? rname : "?"), cap);
    } else {
        n = crash_buf_clamp(n + snprintf(buf + n, cap - (size_t)n, "?"), cap);
    }
    n = crash_buf_clamp(n + snprintf(buf + n, cap - (size_t)n, "\n"), cap);
    int emitted = 0;
    for (int i = 0; i < depth; i++) {
        const char *name = vm_fn_name(vm, frames[i]);
        int k =
            snprintf(buf + n, cap - (size_t)n, "   at %s (fn %d)\n", name ? name : "?", frames[i]);
        if (k < 0 || (size_t)n + (size_t)k >= cap)
            break; /* 超长：整帧丢弃，往下补截断标记 */
        n += k;
        emitted++;
    }
    if (emitted < depth)
        n = crash_buf_clamp(n + snprintf(buf + n, cap - (size_t)n, "   ...\n"), cap);

    size_t off = 0;
    while (off < (size_t)n) {
        ssize_t w = write(2, buf + off, (size_t)n - off);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            break; /* stderr 写失败无路可报，静默放弃（与旧 fflush 一致） */
        }
        off += (size_t)w;
    }
    if (capture)
        vm_oom_report_append(vm, buf, n);
}

void proc_die(VM *vm, Proc *p, Val reason) {
    trace_die(p->pid, val_is_symbol(reason) ? (int)val_get_symbol(reason) : -1);
    /* main() died abnormally → the host must exit non-zero. Set the flag at
     * proc_die entry, BEFORE the active_procs-- below: that decrement can
     * trip the "no live processes" stop path and let the scheduler loop
     * return while the crash report is still being printed, and the reader
     * would see main_crashed == 0 → exit 0 on a crashed main (raced with
     * fprintf to stderr; ~5% in crash tests). */
    if (p->pid == vm->main_pid && !val_is_nil(reason))
        atomic_store(&vm->main_crashed, 1);

    int was_wait_io = (atomic_load(&p->state) == PROC_WAIT_IO);
    atomic_store(&p->state, PROC_DEAD);
    vm_wait_unregister(vm, p);
    atomic_fetch_sub(&vm->active_procs, 1);

    /* Crash visibility (issue #28): a non-nil reason is an abnormal death
     * (div-zero, call-non-function, bad opcode, ...) — print a crash report
     * to stderr with pid, reason symbol, and a stack trace (leaf..root).
     * nil = normal exit (root-frame LOP_RET, rsp == 0): stay fully silent,
     * exactly as before. The stack walk reads p->mem, so this must run
     * before free(p->mem) below. */
    if (!val_is_nil(reason) && !p->oom_dying) {
        /* 'oom 隔离 die 的报告已由 proc_oom_finish 在旧 arena 活着时出过
         * （真实栈帧）；这里换的是新空 arena，不再重复出一份空帧报告。 */
        if (p->mem != NULL) {
            int frames[64];
            int depth = vm_walk_stack(vm, p, frames, 64);
            /* 名字表是 procs_lock 保护的，而报告在无锁段里打 ⇒ 先拷进栈缓冲，
             * 报告只吃这个缓冲（§7-10：直接把 vm_proc_name_get 的裸指针传
             * 出去就是 UAF + data race）。 */
            char name[VM_PROC_NAME_MAX + 1];
            vm_proc_name_copy(vm, p->pid, name);
            crash_report_write(vm, p->pid, name, reason, frames, depth, 0);
        }
        /* main_crashed flag itself is set at proc_die entry above */
    }

    /* Clear from procs[] table under procs_lock to avoid race with io_poller_thread */
    pthread_mutex_lock(&vm->procs_lock);
    vm->procs[p->pid] = NULL;
    vm->procs_count--;
    /* 名字条目的删除落在这段持锁区里（§7-10）：与清槽同一个临界区，所以
     * 「槽还在」与「名字还在」不会分叉；长跑 lifetime 下条目被 free，不涨。 */
    vm_proc_name_clear(vm, p->pid);
    pthread_mutex_unlock(&vm->procs_lock);

    /* Stop VM when no live processes remain.
     * When main() exits, shut the VM down (Gleam/Go semantics: the VM's
     * lifetime is bound to main). Actors parked on external events
     * (WAIT_IO, or WAIT_RECV with nothing to wake them) are killed at
     * once — e.g. a gateway blocked in accept() used to hang the VM
     * forever after a test's main() had already printed its result.
     * Actors still in the runq get a short stall-bounded grace below so
     * already-sent messages drain before the force stop. */
    if (atomic_load(&vm->active_procs) == 0) {
        vm_request_stop(vm);
    } else if (p->pid == vm->main_pid) {
        atomic_store(&vm->main_dead, 1);
        pthread_mutex_lock(&vm->wait_lock);
        Proc *waiting = vm->wait_head;
        vm->wait_head = NULL;
        while (waiting) {
            Proc *next = waiting->wait_next;
            waiting->wait_next = NULL;
            waiting->wait_registered = 0;
            waiting->wait_generation++;
            atomic_fetch_sub(&vm->wait_count, 1);
            waiting = next;
        }
        pthread_mutex_unlock(&vm->wait_lock);
        /* procs_lock 下扫全表：别的 worker 正在 proc_die 摘表，无锁读指针
         * 数组是竞态（老池同一处也是无锁的，池一开就成真）。 */
        pthread_mutex_lock(&vm->procs_lock);
        for (int i = 0; i < vm->procs_cap; i++) {
            Proc *q = vm->procs[i];
            int state = q ? atomic_load(&q->state) : PROC_DEAD;
            if (q && (state == PROC_WAIT_IO || state == PROC_WAIT_RECV)) {
                atomic_store(&q->state, PROC_DEAD);
                atomic_fetch_sub(&vm->active_procs, 1);
            }
        }
        pthread_mutex_unlock(&vm->procs_lock);
        if (atomic_load(&vm->active_procs) == 0)
            vm_request_stop(vm);
        else {
            /* 还有活进程在跑：不收场，只叫醒 poller / worker 复核状态
             * （runq 里可能还有已投递的消息等着排空）。 */
            vm_wake_poller(vm);
            pthread_cond_broadcast(&vm->rq_cond);
        }
    }
    if (was_wait_io && p->wait_fd >= 0) {
        int fd = p->wait_fd;
        p->wait_fd = -1;
        defer_close_push(vm, fd);
    }

    pthread_mutex_lock(&vm->procs_lock);
    /* Walk watchers under procs_lock: the monitor builtin inserts entries
     * under the same lock, so a concurrently-arriving monitor cannot tear
     * the array
     * (issue #123). Invariant: PROC_DEAD is set before this loop, and the
     * loop is the only reader, so every entry inserted before a death is
     * delivered exactly one DOWN here.
     *
     * The Down value is built from tuple/string allocations held only in C
     * locals, and `reason` sits in a C local too, so no collection may run
     * here: reserve the walk's room, then close the gate for the whole walk.
     * (p's heap is freed a few lines below; the request, if any, is dropped
     * with it — no drain needed.) */
    OomCopy no_copy = {NULL, NULL, NULL}; /* down 消息是就地搭的，没有现成的树 */
    proc_reserve_heap(p, p->watcher_count * down_msg_heap_bytes(vm, reason), no_copy);
    proc_gc_enter(p);
    for (int i = 0; i < p->watcher_count; i++) {
        int wid = p->watchers[i];
        Proc *w = vm->procs[wid];
        if (!w || atomic_load(&w->state) == PROC_DEAD)
            continue;
        /* Build the Down value on the CURRENT process p's heap (p is not
         * executing here → safe), then cross-heap-deliver via mbox_deliver,
         * which serializes into a malloc'd fragment and wakes the watcher
         * under its mbox_lock if blocked on recv. */
        Val msg = down_msg_build(vm, p, p->watcher_refs[i], val_pid(p->pid), reason);
        mbox_deliver(vm, p, w, msg);
    }
    proc_gc_leave(p);
    pthread_mutex_unlock(&vm->procs_lock);

    /* 未投递的消息连同其中的资源一起还掉（与并发发送方由 mbox_lock 串行） */
    mbox_drain(p);

    /* Release heap memory now that DOWN messages have been sent.
     * watchers/watcher_refs are NOT freed here — another thread may be
     * concurrently in the monitor builtin accessing them. They are freed in
     * vm_free. p->ccall is NULL here by construction: a dying proc is not
     * inside a C call, and do_ccall's arena lives on that call's own frame. */
    /* 活堆兑底（§6.3）：owner 是死者的资源（含忘 close 的）逐个释放。
     * 必须在 free 之前、DOWN 广播之后（广播里的 reserve 可能触发收集、
     * 移动堆对象）。 */
    if (p->mem)
        resource_release_space(p->mem, p->heap_ptr, p->pid, 0);
    free(p->mem);
    free(p->gc_to);
    proc_set_mem(p, NULL, 0);
    p->gc_to = NULL;
    p->heap_ptr = 0;
    p->gc_pending = 0;

    /* Retire the Proc struct itself: watchers/watcher_refs may still be read
     * by a concurrent monitor builtin call, so their free is deferred to
     * vm_free (all threads joined). Without this list the struct would be
     * leaked. */
    pthread_mutex_lock(&vm->procs_lock);
    p->next_retired = vm->retired;
    vm->retired = p;
    pthread_mutex_unlock(&vm->procs_lock);
}

/* Arena 竭尽收场（'oom 隔离 die）：解释器边界（run_proc 的 RELOAD_REGS）
 * 检测到 proc_oom_mark 后进入。与直接 proc_die 的差别只有一处：arena 满
 * 了，proc_die 内部的 DOWN 广播要在 p 的堆上分配 —— 在满 arena 上必然
 * 再度竭尽。所以先把旧 arena 的遗产收干净、换一口新空 arena，再走
 * 共享 proc_die（报告在下面栈还活着时出，proc_die 内被 oom_dying 抑制）。 */
void proc_oom_finish(VM *vm, Proc *p) {
    if (!p->oom_dying)
        return; /* 幂等护栏：mark→finish 只应发生一次 */
    /* 崩溃报告（issue #28 同款格式）：真实栈帧只有现在拿得到 —— 旧
     * arena 还活着。OOR：walk 无分配，纯读。 */
    int sym = vm_intern_symbol(vm, "oom");
    Val reason = val_symbol((uint32_t)sym);
    int frames[64];
    int depth = vm_walk_stack(vm, p, frames, 64);
    char name[VM_PROC_NAME_MAX + 1];
    vm_proc_name_copy(vm, p->pid, name);
    /* 'oom 报告缓冲（§5.8）：只留最近一份 ⇒ 先清掉上一次的，再让下面
     * 两份报告（崩溃行 + 堆直方图）逐行追进来。时刻就是此刻的墙上钟。 */
    vm_oom_report_reset(vm);
    crash_report_write(vm, p->pid, name, reason, frames, depth, 1);
    /* 现场报告：旧 arena 还活着才有得看（下面几行就 free 了）。'oom 的
     * 「为什么」几乎总在「这个 actor 手里攥着什么」里 —— 见 gc.c。 */
    gc_heap_report_oom(vm, p);

    /* 旧 arena 的遗产：归属资源逐个释放（proc_die 原本在 DOWN 广播后做
     * 这一步，顺序前提是 DOWN 构建会移动堆对象 —— 这里旧堆直接整个
     * 释放，先行释放是安全的），然后整个还掉。 */
    resource_release_space(p->mem, p->heap_ptr, p->pid, 0);
    free(p->mem);
    free(p->gc_to);
    free(p->oom_scratch);
    p->oom_scratch = NULL;
    p->oom_scratch_cap = 0;
    /* 新空 arena：proc_die 的 DOWN 构建 / reserve 在它上面跑，不可能
     * 再竭尽；TA_PROC_HEAP0 从 512B 起按需增长。 */
    uint8_t *fresh = calloc(1, TA_PROC_HEAP0);
    proc_set_mem(p, fresh, fresh ? TA_PROC_HEAP0 : 0);
    p->gc_to = NULL;
    p->gc_to_cap = 0;
    p->gc_to_size = 0;
    p->heap_ptr = 0;
    p->sp = 0;
    p->stack_floor = 0;
    p->gc_pending = 0;

    proc_die(vm, p, reason);
    /* 报告抑制标记必须在 proc_die 之后再清：proc_die 内部靠它跳过重复
     * 的空帧报告。 */
    p->oom_dying = 0;
}

/* ================================================================
 * Scheduler
 * ================================================================ */
#define MAX_REDUCTIONS 1000

/* Register a published wait. Proc storage is retained until vm_free, so
 * poll snapshots can safely hold Proc pointers while a concurrent wake
 * removes the registration. */
void vm_wait_register(VM *vm, Proc *p) {
    int needs_wakeup;
    pthread_mutex_lock(&vm->wait_lock);
    if (!p->wait_registered) {
        trace_park(p->pid);
        p->wait_next = vm->wait_head;
        vm->wait_head = p;
        p->wait_registered = 1;
        p->wait_generation++;
        atomic_fetch_add(&vm->wait_count, 1);
    }
    needs_wakeup = atomic_load(&p->state) == PROC_WAIT_IO || atomic_load(&p->recv_deadline_ms) >= 0;
    pthread_mutex_unlock(&vm->wait_lock);
    if (needs_wakeup)
        vm_wake_poller(vm);
}

static void wait_unregister_locked(VM *vm, Proc *p) {
    if (p->wait_registered) {
        Proc **link = &vm->wait_head;
        while (*link && *link != p)
            link = &(*link)->wait_next;
        if (*link == p)
            *link = p->wait_next;
        p->wait_next = NULL;
        p->wait_registered = 0;
        p->wait_generation++;
        atomic_fetch_sub(&vm->wait_count, 1);
    }
}

static void wait_unregister(VM *vm, Proc *p) {
    pthread_mutex_lock(&vm->wait_lock);
    wait_unregister_locked(vm, p);
    pthread_mutex_unlock(&vm->wait_lock);
}

static void drain_wake_pipe(VM *vm) {
    char buf[64];
    while (read(vm->wake_pipe_r, buf, sizeof buf) > 0) {
    }
}

int vm_wait_count(VM *vm) { return atomic_load(&vm->wait_count); }

void vm_wait_unregister(VM *vm, Proc *p) {
    wait_unregister(vm, p);
    vm_wake_poller(vm);
}

/* 关闭 fd 并唤醒所有挂在该 fd 上的 proc（PROC_WAIT_IO, wait_fd==fd）。
 *
 * 为什么不能裸 close(fd)：挂起中的 accept/read/write 以裸 fd 号挂在 poller
 * 的 wait 表上，close() 不会唤醒 poll() waiter；下一轮快照把同一 fd 号重新
 * 上表，一旦 fd 号被新 open 复用，旧 sleeper 被新 socket 的事件唤醒并在陌生
 * fd 上成功 accept/read——僵尸 worker 由此抢走新 listener 的连接。
 *
 * 锁序与顺序（先 close、后拿 wait_lock 唤醒）：
 *   1. close(fd) 不取任何 VM 锁，放在 wait_lock 之前不构成锁序倒置；
 *   2. 先 close 保证被唤醒者重入 syscall 时 fd 必已关闭——若反过来先唤醒，
 *      被唤醒 worker 可能在 close 前重入拿到 EAGAIN，又把同一 fd 号注册回
 *      poll 表，回到要修的状态；先 close 则重入确定性 EBADF → 'eof/Err，
 *      ta 层所有权协议（controller close → 通知 worker 退出）自然走完。
 *   3. close 与拿锁之间的窗口是安全的：此刻 waiter 仍登记在表上，poller
 *      快照 poll 到已关闭的 fd 会得到 POLLNVAL，同样在 wait_lock 下按
 *      「state→RUNNING + unregister + wake」纪律唤醒，重入同样 EBADF；
 *      本函数随后再扫表时这些 proc 已不在表上，扫到的是剩余 waiter。
 * 唤醒循环与 poller 唤醒路径同款纪律：wait_lock 下 state→RUNNING +
 * wait_unregister_locked + vm_wake_proc；摘链改变表结构，故从头重扫。 */
/* 延迟关闭队列（defer_close_drain 由 poller 线程消费）。
 *
 * 为什么不能在本线程 close()：挂起中的 accept/read/write 以裸 fd 号挂在
 * poller 的 wait 表上，poller 快照后可能正持该 fd 的引用阻塞在 poll() 里。
 * macOS 的 close() 会等同一 fd 上在途系统调用的引用释放才返回——poll 等
 * 不到事件（写端已关/无数据），close 等 poll 返回，互等死锁（现场实
 * 锤：tavm 主线程卡在 close()、poller 卡在 poll()，U 状态连 TERM 都杀
 * 不死，ai6 acp_io_test 稳定 120s 超时的直接根因）。
 *
 * 因此 fd 的真正 close() 挪到 poller 线程：poll() 返回后、自身不在
 * poll() 里时执行，此刻全 VM 无任何在途引用，close() 必立即返回。
 * （libuv 对同类问题的同款处理：close 延迟到 poll 循环内。）
 *
 * 保留原「先 close、后唤醒」纪律：waiter 在 fd 确已关闭后才被唤醒，
 * 重入 syscall 确定性 EBADF → 'eof/Err，ta 层所有权协议（controller
 * close → 通知 worker 退出）自然走完；fd 号复用窗口与原实现同级。 */
static void defer_close_push(VM *vm, int fd) {
    int need_wake = 0;
    pthread_mutex_lock(&vm->wait_lock);
    if (defer_queue_contains(vm, fd)) {
        /* 已在队列：同一 fd 绝不二次入队。proc_die 入队 wait_fd 后，资源
         * dtor（lib/process.c proc_dtor）再走 vm_close_fd 是常态路径；若
         * 重复入队，poller 会 close 同一 fd 两次 —— 第二次落在 fd 号复用
         * 之后就是误杀别人的 fd。 */
        pthread_mutex_unlock(&vm->wait_lock);
        return;
    }
    if (vm->defer_close_len == vm->defer_close_cap) {
        int cap = vm->defer_close_cap ? vm->defer_close_cap * 2 : 8;
        int *q = realloc(vm->defer_close_fds, (size_t)cap * sizeof(int));
        if (!q) {
            /* 分配失败退化回旧行为（直接关）——OOM 是例外路径 */
            pthread_mutex_unlock(&vm->wait_lock);
            close(fd);
            return;
        }
        vm->defer_close_fds = q;
        vm->defer_close_cap = cap;
    }
    vm->defer_close_fds[vm->defer_close_len++] = fd;
    if (!vm->io_thread_started) {
        /* 降级/单线程模式：无 poller 消费队列，就地排空。此刻无任何在途
         * poll 引用（无 poller），close() 必立即返回；drain_locked 同时
         * 扫 wait 表唤醒 waiter —— 保持旧实现（直接 close + 唤醒）的全部
         * 外显语义，proc_die 的入队路径也不再滞留。 */
        defer_close_drain_locked(vm);
    } else {
        need_wake = 1;
    }
    pthread_mutex_unlock(&vm->wait_lock);
    if (need_wake)
        vm_wake_poller(vm);
}

/* 仅 poller 线程调用：此刻自身不在 poll() 里，close() 无阻塞风险。
 * 持 wait_lock 依次「pop → close → 唤醒该 fd 上的 waiter」；close 不取
 * 任何 VM 锁，不构成锁序倒置。摘链改变表结构，故从头重扫。 */
static int defer_queue_contains(VM *vm, int fd) {
    for (int i = 0; i < vm->defer_close_len; i++)
        if (vm->defer_close_fds[i] == fd)
            return 1;
    return 0;
}

/* 排空延迟关闭队列（须持 wait_lock 调用）：pop 与 close 同临界区，
 * 「不在队列」当且仅当「已关闭」。close 后按「先 close、后唤醒」纪律
 * 扫 wait 表唤醒该 fd 上的 waiter，并广播 cv（vm_close_fd 的同步等待
 * 依赖此广播）。摘链改变表结构，故从头重扫。 */
static void defer_close_drain_locked(VM *vm) {
    while (vm->defer_close_len > 0) {
        int fd = vm->defer_close_fds[--vm->defer_close_len];
        close(fd);
        Proc *p = vm->wait_head;
        while (p) {
            if (atomic_load(&p->state) == PROC_WAIT_IO && p->wait_registered && p->wait_fd == fd) {
                atomic_store(&p->state, PROC_RUNNING);
                wait_unregister_locked(vm, p);
                vm_wake_proc(vm, p);
                p = vm->wait_head; /* list mutated — restart scan */
                continue;
            }
            p = p->wait_next;
        }
        pthread_cond_broadcast(&vm->defer_close_cv);
    }
}

static void defer_close_drain(VM *vm) {
    pthread_mutex_lock(&vm->wait_lock);
    defer_close_drain_locked(vm);
    pthread_mutex_unlock(&vm->wait_lock);
}

void vm_close_fd(VM *vm, int fd) {
    defer_close_push(vm, fd);
    /* 同步语义保持：等 poller 真正执行 close() 再返回。drain 里 pop 与
     * close 同在 wait_lock 临界区内完成，故「不在队列」当且仅当已关闭。
     * 等待期间不持任何其他 VM 锁，与 poller 无互等可能 —— 死锁根因
     * （worker 卡内核 close vs poller 卡 poll）在这里被切断。
     *
     * 降级/单线程模式由 push 就地排空，这里不会等待。停机竞态熔断：若
     * vm_request_stop 恰落在 poller 最后一轮 drain 之后（poller 退出前
     * 不再消费队列），不能永等 —— vm_threads_stop 的 join 后收尾排空会
     * 兜底关掉残留 fd，仅「返回 ⟹ 已关」的保证在停机窗口放宽。 */
    pthread_mutex_lock(&vm->wait_lock);
    while (defer_queue_contains(vm, fd) && !atomic_load(&vm->stop))
        pthread_cond_wait(&vm->defer_close_cv, &vm->wait_lock);
    pthread_mutex_unlock(&vm->wait_lock);
}

static void *io_poller_thread(void *arg) {
    VM *vm = (VM *)arg;
    while (!atomic_load(&vm->stop)) {
        /* 信号停机请求（#624）：handler 的 wake pipe write 已把阻塞中的
         * poll() 叫醒，这里在正常线程看到标志、走唯一决策点 —— serve 型
         * 长驻程序（全员阻塞在 poll/recv）的停机因此即时，不必等 worker
         * 的 timedwait 一拍。标志未置时行为与从前逐字节一致。 */
        if (vm_signal_pending()) {
            vm_request_stop(vm);
            break;
        }
        pthread_mutex_lock(&vm->wait_lock);
        int count = 1;
        for (Proc *p = vm->wait_head; p; p = p->wait_next)
            if (atomic_load(&p->state) == PROC_WAIT_IO)
                count++;
        struct pollfd *pfds = calloc((size_t)count, sizeof(*pfds));
        Proc **procs = calloc((size_t)count, sizeof(*procs));
        unsigned *generations = calloc((size_t)count, sizeof(*generations));
        if (!pfds || !procs || !generations) {
            free(pfds);
            free(procs);
            free(generations);
            pthread_mutex_unlock(&vm->wait_lock);
            usleep(1000);
            continue;
        }
        pfds[0].fd = vm->wake_pipe_r;
        pfds[0].events = POLLIN;
        int n = 1;
        /* timer 死线经 dylib 注册的钩子取（lib/timer.c vm_load_self 装）；
         * 未引用 timer.* 时钩子为 NULL，deadline 保持 -1（无死线）。 */
        int64_t deadline = vm->timer_deadline_hook ? vm->timer_deadline_hook(vm) : -1;
        for (Proc *p = vm->wait_head; p; p = p->wait_next) {
            int state = atomic_load(&p->state);
            int64_t d = state == PROC_WAIT_IO     ? atomic_load(&p->wait_deadline_ms)
                        : state == PROC_WAIT_RECV ? atomic_load(&p->recv_deadline_ms)
                                                  : -1;
            if (d >= 0 && (deadline < 0 || d < deadline))
                deadline = d;
            if (state == PROC_WAIT_IO) {
                pfds[n].fd = p->wait_fd;
                pfds[n].events = p->wait_events;
                procs[n] = p;
                generations[n] = p->wait_generation;
                n++;
            }
        }
        pthread_mutex_unlock(&vm->wait_lock);

        int timeout = -1;
        if (deadline >= 0) {
            int64_t delta = deadline - mono_now_ms();
            timeout = delta <= 0 ? 0 : delta > INT_MAX ? INT_MAX : (int)delta;
        }
        int result = poll(pfds, (nfds_t)n, timeout);
        int64_t now = mono_now_ms();
        if (result > 0 && (pfds[0].revents & POLLIN))
            drain_wake_pipe(vm);
        defer_close_drain(vm); /* poll() 之外，无在途引用：close 无阻塞风险 */

        for (int i = 1; i < n; i++) {
            Proc *p = procs[i];
            if (!p || !(pfds[i].revents & (POLLIN | POLLOUT | POLLERR | POLLHUP | POLLNVAL)))
                continue;
            pthread_mutex_lock(&vm->wait_lock);
            int waiting = p->wait_registered && p->wait_generation == generations[i] &&
                          atomic_load(&p->state) == PROC_WAIT_IO;
            if (waiting) {
                atomic_store(&p->state, PROC_RUNNING);
                wait_unregister_locked(vm, p);
                vm_wake_proc(vm, p);
            }
            pthread_mutex_unlock(&vm->wait_lock);
        }

        /* Expire registered waits only; recv-after keeps its mailbox lock
         * ordering so a message and timeout cannot enqueue the proc twice. */
        pthread_mutex_lock(&vm->wait_lock);
        Proc *p = vm->wait_head;
        while (p) {
            int state = atomic_load(&p->state);
            int64_t d = state == PROC_WAIT_IO     ? atomic_load(&p->wait_deadline_ms)
                        : state == PROC_WAIT_RECV ? atomic_load(&p->recv_deadline_ms)
                                                  : -1;
            if (d >= 0 && now >= d) {
                if (state == PROC_WAIT_RECV) {
                    pthread_mutex_unlock(&vm->wait_lock);
                    pthread_mutex_lock(&p->mbox_lock);
                    if (atomic_load(&p->state) == PROC_WAIT_RECV &&
                        atomic_load(&p->recv_deadline_ms) >= 0 &&
                        now >= atomic_load(&p->recv_deadline_ms)) {
                        atomic_store(&p->recv_deadline_ms, RECV_AFTER_EXPIRED);
                        atomic_store(&p->state, PROC_RUNNING);
                        pthread_mutex_unlock(&p->mbox_lock);
                        wait_unregister(vm, p);
                        vm_wake_proc(vm, p);
                    } else {
                        pthread_mutex_unlock(&p->mbox_lock);
                    }
                    pthread_mutex_lock(&vm->wait_lock);
                    p = vm->wait_head;
                    continue;
                } else if (state == PROC_WAIT_IO && p->wait_registered) {
                    atomic_store(&p->state, PROC_RUNNING);
                    wait_unregister_locked(vm, p);
                    vm_wake_proc(vm, p);
                    p = vm->wait_head;
                    continue;
                }
            }
            p = p->wait_next;
        }
        pthread_mutex_unlock(&vm->wait_lock);
        if (vm->timer_fire_hook)
            vm->timer_fire_hook(vm, now);
        free(pfds);
        free(generations);
        free(procs);
    }
    pthread_mutex_lock(&vm->rq_lock);
    pthread_cond_broadcast(&vm->rq_cond);
    pthread_mutex_unlock(&vm->rq_lock);
    return NULL;
}

/* wake_poller 也被信号 handler 直调（#624）：插桩的内存访问会在信号上下文
 * 进 TSAN 运行时抢锁。本函数不碰任何同步原语（读一个 int + write 一字节，
 * write 是 POSIX 钦定的 async-signal-safe 调用），关掉插桩无观测损失。 */
__attribute__((no_sanitize("thread"))) void vm_wake_poller(VM *vm) {
    if (vm->wake_pipe_w < 0)
        return;
    char b = 0;
    /* 丢弃返回值：管道满/读端已关闭时没有补救动作，唤醒丢了也只影响
     * 本轮那个 poll 的时延。 */
    (void)write(vm->wake_pipe_w, &b, 1);
}

/* io poller 生命周期，独立成对导出：轻量宿主（tavm）只需要这一个
 * 事件驱动，不用 worker 池。 */
void vm_poller_start(VM *vm) {
    /* 这里刻意不归零 vm->stop：信号可能在镜像加载期（handler 已装、本轮 run
     * 未起）到达，在此归零就把那次停机请求吞掉（#358）。归零移到 vm_run
     * 收尾 —— 「一轮 run 结束即清零」同样保证下一轮从头计。 */

    /* The wake pipe lets arm sites publish registrations/deadlines and lets
     * shutdown interrupt an idle poll. */
    int wp[2];
    if (pipe(wp) == 0) {
        fcntl(wp[0], F_SETFL, fcntl(wp[0], F_GETFL, 0) | O_NONBLOCK);
        fcntl(wp[1], F_SETFL, fcntl(wp[1], F_GETFL, 0) | O_NONBLOCK);
        vm->wake_pipe_r = wp[0];
        vm->wake_pipe_w = wp[1];
    } else {
        fprintf(stderr, "scheduler: failed to create poller wake pipe\n");
        abort();
    }

    /* Single-threaded hosts (the wasm build runs without -pthread) cannot
     * create real threads: degrade to "poller absent" instead of aborting —
     * pure-compute programs and synchronous message sends run normally; only
     * io readiness wakeups and recv/deadline scans go unserviced (the same
     * degraded mode the Playground shipped with). Native pthread_create
     * failure means resource exhaustion, so keep it loud on stderr. */
    if (pthread_create(&vm->io_thread, NULL, io_poller_thread, vm) != 0) {
        /* 每进程只吵一次：Playground 同一模块实例里反复 callMain，逐次刷屏
         * 没有信息量（同一次降级原因不变）。 */
        static int degraded_warned = 0;
        if (!degraded_warned) {
            fprintf(stderr,
                    "scheduler: io poller thread unavailable; io/timeout wakeups disabled\n");
            degraded_warned = 1;
        }
        vm->io_thread_started = 0;
        return;
    }
    vm->io_thread_started = 1;
}

/* 线程收尾的唯一出口（#638）：request stop → 等全部 worker 报「不再跑
 * proc」→ join worker 池 → join io poller → join 后排空残留 close 队列 →
 * 点亮 threads_join_done。只在主线程调用：vm_run 收尾一处；宿主退出漏斗
 * （main.c poller_join_at_exit）的主线程分支是另一处（主线程 exit 时不再
 * 回到 vm_run 收尾）。
 *
 * 等全量 done 再 join 是确定性的关键（评审 A5）：done 位只有两个来源 ——
 * worker 正常返回 loop（worker_thread_entry），或进退出漏斗时由漏斗登记
 * （两者互斥、且都发生在该 worker 停跑 proc 之后）。全量 done 之后不可
 * 能再有新的漏斗进入者，exiting_mask 快照才能作为 skip 判据；在快照之前
 * join 到一个正在漏斗里等 threads_join_done 的线程会永等。stop 在此之前
 * 已发布，等待有界：各 worker 跑完当前片即返回。漏斗里的 worker 跳过
 * join：它活着但永不返回（进程退出检查只报 finished-unjoined，活着的它
 * 不报），等它的是放行后的 _exit，不是 join。 */
void vm_threads_stop(VM *vm) {
    vm_request_stop(vm);
    unsigned long long full = vm->workers_created ? (1ULL << vm->workers_created) - 1 : 0;
    while ((unsigned long long)atomic_load(&vm->workers_done_mask) != full)
        sched_yield();
    unsigned long long skip = (unsigned long long)atomic_load(&vm->exiting_mask);
    for (int i = 0; i < vm->workers_created; i++) {
        if (skip & (1ULL << i))
            continue; /* 退出漏斗里的 worker：join 会死锁（见函数注释） */
        pthread_join(vm->workers[i], NULL);
    }
    vm->workers_created = 0;
    /* 位图随本轮收尾归零（与 vm_run 尾的 stop 归零同一纪律）：漏斗里等
     * threads_join_done 的 worker 只读 threads_join_done，不再触碰位图。 */
    atomic_store(&vm->workers_done_mask, 0);
    atomic_store(&vm->exiting_mask, 0);
    if (vm->io_thread_started) {
        vm->io_thread_started = 0;
        pthread_join(vm->io_thread, NULL);
        /* join 后收尾：排空残留关闭队列并广播，正在 vm_close_fd 里等待的
         * worker 得以返回（stop 时刻理论已无等待者，防御性保证）。 */
        defer_close_drain(vm);
    }
    atomic_store(&vm->threads_join_done, 1);
}

/* ================================================================
 * Run loop（原 main.c 的 sched，归位到调度器）
 *
 * runq 逐个跑到死/阻塞。收场（退出）语义在这里统一 —— MT 硬点 c：
 * 「任一 worker 满足收场条件 → vm_request_stop（唯一决策点 + 广播）→ 各
 * worker 从 stop 退出」。三条收场路径：
 *
 *   entry 终止后先排空 DRAIN_QUANTA 片（已投递、已入队的消息要跑完再收场）；
 *   entry 异常死亡，或 runq 排空且 entry 已终止；
 *   空转（runq 空 & 无忙 worker & wait 表空）连续 DEADLOCK_IDLE_MS 毫秒 → fatal。
 *
 * 停下来的 proc（recv 等不到消息）不算死锁：main 还活着就 BEAM 语义地等，
 * 不报；main 死后由 proc_die 的 main-死亡清算接管（见那里的注释）。
 *
 * 池大小 = vm->nworkers：本线程 + (nworkers-1) 条线程，都是 worker_loop。
 * 本线程不是「第 0 个特例」，它是池成员之一（也 join 别人）；nworkers<=1
 * （显式 NWORKERS=1 / 库形态）时一条线程都不建 —— “单线程”不是一条平行分支，
 * 只是池大小为 1。
 * ================================================================ */

/* 池上限：worker 句柄在 VM 结构里（TA_MAX_WORKERS，见 ta.h）；启动参数
 * 与 ctx 用栈数组装（不需 malloc 失败路径）。 */

/* 池 worker 的启动参数：VM + entry pid。没有 per-worker 可变态（老版的
 * WorkerCtx.current_proc 只在 force-stop 路径写、无人读，已丢）—— proc
 * 的恢复态在 Proc 里（D2），当前 proc 由调用方显式传入。slot 是本线程在
 * workers[] 里的下标，出生即定（喂给 tls_worker_slot）。 */
typedef struct {
    VM *vm;
    int entry_pid;
    int ring_idx; /* flight recorder 的 per-worker ring 下标 */
    int slot;     /* workers[] 下标 */
} WorkerCtx;

/* 本线程的池槽号：worker_thread_entry 出生即写，主线程 / 非池线程保持
 * -1。退出漏斗用它把「我在漏斗里」登记进 VM 的位图 —— 槽号是线程身份，
 * 不依赖 workers_created 的发布时序（worker 可能在主线程循环赋值
 * workers_created 之前就跑完 proc 并发起 exit，靠扫描 workers[] 会漏）。
 * 读它的是本线程自己，无并发。 */
static _Thread_local int tls_worker_slot = -1;

int vm_current_worker_slot(void) { return tls_worker_slot; }

static void worker_loop(VM *vm, int entry_pid, int ring_idx);

/* inspect 的 prof.start 消费点（§5.6）：worker_loop 顶部 atomic_exchange 认领后
 * 调到这里 —— 服务线程（lib/inspect.c）不能自己武装（prof_arm/prof_init 只准在
 * worker 正常上下文调，ta.h 的 profiler API 注释）。
 *
 * 动作就是「按 kinds 武装」，不调 prof_finish、不动 out_base/dump_seq（stop 后
 * 再 start 沿用第一份）。base 按设计 §5.5 拼成 "<dir>/prof-live"（请求里不放
 * base：dir 是调用方给的那个目录）。谁认领谁 free：req 与 req->dir 都在这里还。
 * 一行 stderr 都不打（D9：inspect 会话不得留 "profiler:" 痕迹）。 */
static void inspect_prof_consume(VM *vm, InspectProfReq *req) {
    size_t n = strlen(req->dir) + sizeof "/prof-live";
    char *base = malloc(n);
    if (base != NULL) {
        snprintf(base, n, "%s/prof-live", req->dir);
        prof_arm_kinds(vm, base, req->kinds, req->alloc_shift);
        free(base);
    }
    free(req->dir);
    free(req);
}

static void *worker_thread_entry(void *arg) {
    WorkerCtx *wc = arg;
    tls_worker_slot = wc->slot;
    worker_loop(wc->vm, wc->entry_pid, wc->ring_idx);
    /* 报「本 worker 不再跑 proc」：vm_threads_stop 等全量 done 之后才决定
     * join 谁 —— 此后不可能再有新的漏斗进入者，skip 判据（exiting_mask）
     * 才是确定性的（评审 A5）。置位后线程随即退出，join 立等可取。 */
    atomic_fetch_or(&wc->vm->workers_done_mask, 1ULL << wc->slot);
    return NULL;
}

/* entry 终止后的排空片上限：有界才有收场 —— 无限自旋的 actor 会永远再
 * 入队，无界排空 = 永不收场。计数是 VM 级原子的（vm->drain），因为语义是
 * 「全局还能再跑几片」：每 worker 一份各自数到上限就提前 N 倍收场。 */
#define DRAIN_QUANTA 64

/* 空窗要**连续**成立多少毫秒才判死锁。判据按「时长」而不是「连续采到几拍」，
 * 因为采样者一侧压根没有 100ms 的拍子：worker 只要被 runq_enqueue 的
 * cond_signal 叫醒、或进 rq_lock 时发现 rq_count != 0，就整个跳过
 * cond_timedwait 直接采下一拍 —— 两拍间隔是微秒级，不是 100ms。
 * 而「唤醒交接」本身在判据眼里就是一个真空窗：投递方把
 * 【state 发布成 PROC_RUNNING + 摘 wait 表】做完、还没走到【入 runq】的那
 * 一段，busy_workers/rq_count/wait_count 三个数全为 0（这段还要抢 rq_lock，
 * 而 idle worker 每拍都要拿它，被排队/抢占就是十微秒到毫秒级）。数拍子
 * 会把这种瞬态当成死锁报掉并 exit 1 —— 于是 test-inspect 的 driver 在
 * case_churn 里 2–27% 假 deadlock（P3-T9b）。
 * 改成「连续空窗 ≥ DEADLOCK_IDLE_MS」：真死锁（没人可跑、没人挂起、entry
 * 还活着）永远满足；任何一次采到「有活可跑 / 有挂起者」都把起点清掉，
 * 所以毫秒级的交接瞬态再也凑不满时长。数值沿用旧版 2 拍 × 100ms 的
 * 防误报窗口。 */
#define DEADLOCK_IDLE_MS 200

/* 取 procs[] 里的 Proc（procs_lock 下的短锁读）。procs[] 是固定容量、
 * 不 realloc 的 pid 索引表（见 proc_new），但「摘除」（proc_die 置 NULL）
 * 与「读取」（worker 出队、entry 存活判定）在多线程下并发，指针数组自身
 * 不是原子的 —— 池一开就必须在锁下读。Proc 本体不立即 free（proc_die
 * 退休到 vm->retired），所以出锁后用指针不是 use-after-free。 */
Proc *vm_proc_lookup(VM *vm, int pid) {
    if (pid < 0 || pid >= (int)vm->procs_cap)
        return NULL;
    pthread_mutex_lock(&vm->procs_lock);
    Proc *p = vm->procs[pid];
    pthread_mutex_unlock(&vm->procs_lock);
    return p;
}

/* SIGUSR2 attach 的消费点：worker_loop 顶部轮询认领后调到（正常上下文，
 * 可以做 IO / malloc——这些绝不能进 signal handler，#612 同一条纪律）。
 *
 * 状态机（无锁，消费点只有一个 worker 同一时刻在跑）：
 *   off → on    prof_init(base) + 置 armed 门；stderr 报文件前缀
 *   on  → dump  之后每发 USR2 = 「现在就要快照」：写 prof-<n> 并继续采样
 *   finish → prof_finish 自然出终局报告
 * 没有 off：诊断场景要数据持续累积，中途关采样没有用户。
 * 简单可预测：一发 USR2 一定有可见响应，不会猜。dump 时序 = 快照发生在
 * 下一轮 worker_loop 顶部，采样计数含「arm 到 dump」整段。
 * 无 TA_PROF_REQ：消费点 no-op（handler 已无条件注册，USR2 不杀进程）。
 * base 取自 env：宿主不用传参，信号本身带不了负载。 */
static void prof_attach_consume(VM *vm) {
    const char *dir = getenv("TA_PROF_REQ");
    if (!dir || !*dir)
        return; /* 没装请求目录：门铃空响，安全 no-op */
    if (!atomic_load_explicit(&vm->prof, memory_order_acquire)) {
        prof_arm(vm, dir);
        if (atomic_load_explicit(&vm->prof, memory_order_acquire)) {
            atomic_store_explicit(&vm->prof_live_armed, 1, memory_order_relaxed);
            fprintf(stderr, "profiler attached (SIGUSR2); next USR2 dumps to %s/prof-<n>\n", dir);
        } else {
            fprintf(stderr, "profiler attach failed (out of memory)\n");
        }
    } else {
        /* 已武装：这次 USR2 = 立即 dump 快照（采集继续，进程不死）。
         * 输出目录用 env 的 dir，不用 ps->out_base（那是 --profile 的文件
         * 基名，两个场景可以同时在场）。 */
        prof_dump_live(vm, dir);
    }
}

static void worker_loop(VM *vm, int entry_pid, int ring_idx) {
    int64_t empty_since = -1; /* 连续「空转」采样起点（毫秒；-1 = 本拍有活，见 DEADLOCK_IDLE_MS） */
    trace_bind(vm, ring_idx);
    for (;;) {
        /* 收场已决策（别的 worker，或 proc_die 的无活进程清算）：退出。
         * 这里是读决策的唯一地方，写决策的唯一地方是 vm_request_stop。 */
        if (atomic_load(&vm->stop))
            return;
        /* 信号停机请求（#624）：handler 只留标志（见 g_signal_stop 注释），
         * 这里在正常线程看到并走唯一决策点。空闲 worker 由 timedwait 100ms
         * 兜底，忙 worker 一次执行片内看到 —— 信号最迟一拍内被观测。 */
        if (vm_signal_pending()) {
            vm_request_stop(vm);
            return;
        }
        /* SIGUSR2 attach（prof.c prof_arm/prof_dump_live）：这里正常上下文里
         * 做 IO/开关切换。exchange 认领——两个 worker 同时看到置位时只有
         * 一个消费（并发 arm/disarm 对调用的先后顺序无意义，谁认领谁赢）。 */
        if (atomic_exchange(&vm->prof_dump_req, 0))
            prof_attach_consume(vm);
        /* inspect 的 prof.start 投递（§5.6）：服务线程只往槽里塞 req 就回包
         * （fire-and-forget，真状态用 prof.status 查），武装在这里做。
         * exchange 认领 —— 与上面 prof_dump_req 同一个范式，不然两个 worker
         * 会重复执行，而且会 double-free 同一个 req。 */
        InspectProfReq *prof_req =
            (InspectProfReq *)(void *)atomic_exchange(&vm->inspect_prof_req, (uintptr_t)0);
        if (prof_req != NULL)
            inspect_prof_consume(vm, prof_req);
        /* 忙窗口开：先标忙再出队。出队到跑完之间 rq_count 已经是 0，只有
         * busy_workers 能说明「还有 proc 在我手里」—— 封住采样者看到
         * busy==0 && rq_count==0 的假空窗（真死锁 vs 我正跑着）。 */
        atomic_fetch_add(&vm->busy_workers, 1);
        int pid = runq_trydequeue(vm);
        if (pid >= 0) {
            Proc *p = vm_proc_lookup(vm, pid);
            /* 状态复核（捞回老池的防御）：proc 可能在入队后被摘除/判死
             * （proc_die 已 free 掉 p->mem），跑它就踩空内存。 */
            /* 所有权认领（CAS 0→1）。队列里可能出现同一 pid 的冗余条目：
             * 唤醒方读 owner 的时候持有者还没释放、之后又入队了一次。抢不到
             * 所有权说明别人正在跑它，丢掉这条冗余即可 —— 这是「同一 proc
             * 绝不同时被两个 worker 执行」的最后一道闸。 */
            int expected = 0;
            if (p && atomic_load(&p->state) == PROC_RUNNING &&
                atomic_compare_exchange_strong(&p->owner, &expected, 1)) {
                int64_t run_t0 = trace_now();
                prof_arm_proc(p); /* 首片起点 = 真正开跑时刻：入队等待不进账 */
                int r = run_proc(vm, p);
                trace_run_end(pid, run_t0);
                /* 收尾换手：exchange 拿下 owner 的瞬间就让出所有权，同时拿到
                 * 期间有没有人挂过唤醒请求（-1）。 */
                int prev = atomic_exchange(&p->owner, 0);
                /* 发布：预算耗尽必入队；另外「跑的过程中有人唤醒了它」也要
                 * 入队 —— 持有期间唤醒方只挂了请求（典型：ccall 挂起路径刚
                 * vm_wait_register，poller 立刻判定 fd 就绪，而本 worker 还在
                 * rt_ccall_at 收尾写槽）。两种条件共用一次入队，不能各入一次。
                 * r == R_DIED 时 proc_die 已摘表，不发布。 */
                if (r == R_YIELD || (r != R_DIED && prev < 0))
                    runq_enqueue(vm, pid);
            }
            atomic_fetch_sub(&vm->busy_workers, 1); /* 忙窗口关 */
            empty_since = -1;                       /* 有活可跑：连续空窗计时清零 */
            /* entry 终止不立刻收场（tavm 同款）：send 已投递、receiver 已
             * 入 runq 的消息要排空再收场，否则消息往返类测试连 PASS 都来
             * 不及打。排空有界 —— 见 DRAIN_QUANTA：够数就收场，仍在 recv
             * 的后台 proc 随 VM 终止（与 main-死亡语义一致）。 */
            if (atomic_load(&vm->entry_done) &&
                atomic_fetch_add(&vm->drain, 1) + 1 >= DRAIN_QUANTA) {
                vm_request_stop(vm);
                return;
            }
            continue;
        }
        atomic_fetch_sub(&vm->busy_workers, 1); /* 忙窗口关：runq 是空的 */
        /* 收场：entry 已终止（消息排空完），或 entry 异常死亡（proc_die
         * 已把它从 procs[] 摘除）—— VM 随 main 终止，main 崩溃不报
         * deadlock，退出码看 main_crashed。 */
        if (atomic_load(&vm->entry_done) || !vm_proc_lookup(vm, entry_pid)) {
            vm_request_stop(vm);
            return;
        }
        /* 空转：可跑的都跑完了，阻塞者都在 wait 表（recv / WAIT_IO），
         * poller 或投递会 runq_enqueue 唤醒（enqueue 侧 signal rq_cond），
         * 所以阻塞等条件变量而不是 usleep 轮询 —— 轮询曾在 1M actor 阻塞
         * 场景烧满单核（每拍 O(n) 扫 wait 链表）。100ms 超时既是死锁采样
         * 的节拍，也是漏掉一次广播/收场的兜底。 */
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_nsec += 100 * 1000 * 1000;
        if (deadline.tv_nsec >= 1000 * 1000 * 1000) {
            deadline.tv_sec += 1;
            deadline.tv_nsec -= 1000 * 1000 * 1000;
        }
        pthread_mutex_lock(&vm->rq_lock);
        if (atomic_load(&vm->rq_count) == 0 && !atomic_load(&vm->stop)) {
            vm->rq_waiters++;
            pthread_cond_timedwait(&vm->rq_cond, &vm->rq_lock, &deadline);
            vm->rq_waiters--;
        }
        pthread_mutex_unlock(&vm->rq_lock);

        /* 收场/终止决策可能在上一拍等待期间被发布：entry 正常返回不经过
         * proc_die（op_ret 直接置 entry_done），wait 表本来就空，而 stop 要
         * 等某个 worker 空转到收场分支才置位。若在这里不复读这两个决策，
         * 「poller 唤醒路径上 unregister→enqueue 之间的瞬态空窗」给空窗计时
         * 攒下第 1 拍，entry 死后的空表把时长凑满 —— 对一个刚刚正常跑完
         * 打出 PASS 的程序报 deadlock，还顺带在 exit 前跳过 poller join
         * （#638：TSAN 把这条 finished-unjoined 线程报成 thread leak）。
         * 复读后 continue：loop 顶重读 stop，空转分支里 entry_done 走唯一
         * 收场决策点。真死锁（entry 活着、无人可跑也无人挂起、无收场决策）
         * 空窗时长判据依旧成立，不受影响。 */
        if (atomic_load(&vm->stop) || atomic_load(&vm->entry_done))
            continue;
        /* 死锁判据：没有任何可跑的（runq 空 + 没有 worker 手上有活）也没有
         * 任何挂起的（wait 表空）—— 有挂起者就不算死锁（BEAM 语义：main 还
         * 活着就等投递；main 死后走 proc_die 的清算，不在这里报）。 */
        if (atomic_load(&vm->busy_workers) == 0 && atomic_load(&vm->rq_count) == 0 &&
            vm_wait_count(vm) == 0) {
            /* 只在「本拍空」时推进起点：任何一拍看到有活/有挂起者就把
             * 起点清掉（见 DEADLOCK_IDLE_MS）。 */
            int64_t now = mono_now_ms();
            if (empty_since < 0)
                empty_since = now;
            else if (now - empty_since >= DEADLOCK_IDLE_MS)
                fatal("deadlock: no runnable or waiting procs");
        } else {
            empty_since = -1;
        }
    }
}

/* 宿主入口：起 io poller、把 entry 入 runq、起 worker 池（本线程是池成员
 * 之一）、join、收尾停 poller。三段非阻塞 cfunc（net.connect/read…）靠 io
 * poller 唤醒重入；recv 投递与 WAIT_IO 就绪都经 runq_enqueue 重新入队。
 *
 * 入队纪律（MT 硬点 a）：只有“预算耗尽的 proc”需要 worker 重新入队 ——
 * 阻塞/终止的 proc 由投递方、io poller 或 proc_die 自己管（它们各自入队
 * 或摘表）。解释器不自入队，所以入队后没人再用同一个恢复态续跑。
 *
 * 收场计数按「一次 run」归零（stop 在 vm_run 收尾归零）：这两个计数
 * 是 VM 级的，同一个 VM 再跑一轮必须从头计。 */
void vm_run(VM *vm, Proc *entry) {
    atomic_store(&vm->busy_workers, 0);
    atomic_store(&vm->drain, 0);
    /* entry 建帧 + 恢复点发布：本轮 run 的初始化，必须恰好一次、且在起
     * worker 之前 —— 池里每个 worker 都跑 worker_loop，让它顺带建帧就
     * 等于让 worker B 去改 worker A 已经拿去跑的 entry 的恢复态。
     * 无图像（fn_count == 0，C 后端）时 entry 帧由宿主在调 vm_run 之前就建
     * 好了（pc/base/sp 已是原生 stage 的恢复点），这里再按 fn 表覆写只会把
     * 恢复点写坏 —— 帧从哪来，只有一处说了算。 */
    if (vm->fn_count > 0)
        proc_frame_init(vm, entry, 0, val_nil());
    vm_poller_start(vm);
    runq_enqueue(vm, entry->pid);

    /* worker 池：本线程 + nthreads 条线程 = nworkers 个 worker_loop。 */
    int nthreads = vm->nworkers - 1;
    if (nthreads > TA_MAX_WORKERS)
        nthreads = TA_MAX_WORKERS;
    /* trace 队列必须在起线程之前分配：worker 起手 trace_bind 拿 TLS 门。 */
    trace_pool_alloc(vm, nthreads + 1);
    WorkerCtx ctxs[TA_MAX_WORKERS];
    int created = 0;
    for (int i = 0; i < nthreads; i++) {
        ctxs[i].vm = vm;
        ctxs[i].entry_pid = entry->pid;
        ctxs[i].ring_idx = i + 1;
        ctxs[i].slot = i;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        /* 32 MiB：解释器用宿主栈做 RStack 底（见 proc_stack），默认 8 MiB
         * 在深递归 + 大局部下会打穿 --- 老池同款数值。 */
        pthread_attr_setstacksize(&attr, 1 << 25);
        /* 建不出来就少一个 worker：无 -pthread 的宿主（wasm）pthread_create
         * 直接失败，退化成纯内联单线程 —— 并行度小 ≠ 结果不同，语义仍正
         * 确，与 io poller 的降级同一条路（见 vm_poller_start），不 abort。 */
        int ok = (pthread_create(&vm->workers[i], &attr, worker_thread_entry, &ctxs[i]) == 0);
        pthread_attr_destroy(&attr);
        if (!ok)
            break; /* created == i 是 join 的不变量：不能跳过失败项再建后面的 */
        created++;
    }
    vm->workers_created = created;

    /* 本线程也干活（先干活再 join）：池成员之一，不是纯 joiner。
     * join 本体在 vm_threads_stop（唯一收尾出口，#638）。 */
    worker_loop(vm, entry->pid, 0);

    vm_threads_stop(vm);
    /* stop 在「一轮 run 收尾」归零（见 vm_poller_start 的注释）：下一轮 run
     * 从头计，同时不吞掉本轮起跑前到达的停机请求。 */
    atomic_store(&vm->stop, 0);
}
