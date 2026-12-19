#ifndef TA_H
#define TA_H

#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================
 * Module ABI version
 * ============================================================
 * A dynamically-loaded C module (lib/<mod>.c) is compiled against this header
 * and manipulates NaN-boxed Vals, VM structs and the opcode set directly, so
 * a module built against a different ta.h corrupts memory silently. The probe
 * below makes that detectable: the loader reads it back with dlsym and refuses
 * a module whose ABI differs from the VM's (find_cfunc_autoload, src/main.c).
 *
 * The probe is defined here, not in each module, because including ta.h is the
 * one thing every module already does — so a module cannot be "built against
 * ta.h but forget the probe" (an independent build flag could be forgotten,
 * which would reject a perfectly good module). The weak linkage lets the
 * header be included by the host's several translation units and by any number
 * of modules at once, all without a duplicate-symbol error; the loader's
 * dlsym(handle, ...) still finds each module's own definition.
 *
 * Bump TA_ABI_VERSION whenever Val layout, the opcode set, or a ta.h struct a
 * module can touch changes. Every module must then be rebuilt.
 *
 * 两把互不相干的锁：这把守「C 模块 .so ↔ VM」的二进制接口，另一把是
 * TA_BC_VERSION（bytecode 段），守「.tabc 图像 ↔ 装载器」的字节流格式。两者
 * 的产物由不同工具在不同时间生成（cc 编 .so，TA 编译器出 .tabc），陈旧与否
 * 也不同步，所以不共用一个计数器：加一条 opcode 会同时撞两把（指令集变了，
 * 图像编码也变了），改一个模块可见的结构体只撞这把。
 *
 * 10：VM 新增 oom_report/oom_mutex（'oom 报告缓冲）；trace.c 抽出
 * trace_sink_start / trace_groups_set / trace_status_get + TraceStatus。
 * 11：分配采样（§5.8.1）——VM 新增 alloc_prof_shift / inspect_prof_req；
 * ta.h 新增 InspectProfReq / PROF_CPU / PROF_ALLOC / ta_tls_vm 与
 * alloc_prof_bump / prof_arm_kinds / prof_collect_bytes。
 * 12：profiler 的输出半边（§5.6）—— ta.h 新增 ProfEntry / ProfSnapshot 与
 * prof_snapshot_take / prof_snapshot_free / prof_dump_kinds / PROF_OUT_*。 */
#define TA_ABI_VERSION 12

__attribute__((weak)) int ta_abi_version(void) { return TA_ABI_VERSION; }

/* ============================================================
 * Value representation — NaN-boxing (64-bit)
 * ============================================================ */

typedef uint64_t Val;

/* Extract the 16-bit tag from a NaN-boxed value — see ta_inline.h */

/* NaN-boxing tags: bits [63:48] of the 64-bit value.
 *
 * All tags live in the IEEE 754 "exponent all-ones, sign=1" zone — the
 * negative NaN range — so no finite double can collide with a tag: a finite
 * double has exponent <= 0x7FE, giving a top 16 bits of at most 0xFFEF.
 * TAG_FIRST starts at 0xFFF1 so that -Inf (exactly 0xFFF0000000000000,
 * top 16 bits 0xFFF0) also stays outside the tag range and round-trips as a
 * plain float. The only remaining colliders are NaN bit patterns, which are
 * canonicalized at box time (val_float / val_from_double, ta_inline.h).
 *
 * Normal doubles are stored as-is. Non-double types use the high
 * 16 bits as a tag; the low 48 bits carry payload.              */
#define TAG_FIRST 0xFFF1
#define TAG_INT 0xFFF1
#define TAG_NIL 0xFFF2
#define TAG_TRUE 0xFFF3
#define TAG_FALSE 0xFFF4
#define TAG_SYM 0xFFF5
#define TAG_PAIR 0xFFF6
#define TAG_PID 0xFFF7
#define TAG_CLOS 0xFFF8 /* 载荷 = HeapClosure*（有自由变量的闭包） */
#define TAG_STRING 0xFFF9
#define TAG_BYTES 0xFFFA
#define TAG_CLOS_ID 0xFFFB /* 载荷 = fn_id 本身（nfree==0，零堆分配）；判形见 val_closure_entry */
#define TAG_RESOURCE 0xFFFC /* opaque C resource (heap pointer to HeapResource) */
#define TAG_TUPLE 0xFFFD    /* fixed-arity tuple (heap pointer to HeapTuple) */
#define TAG_LAST TAG_TUPLE  /* 表满了：0xFFFE/0xFFFF 仍落在 float 区，别再加 tag */

/* TAG_NATIVE：可调用 cfunc 值，载荷 = vm->cfuncs 下标（link_unit 装载期按名
 * 解析一次，带点名先 dlopen 自动加载；CALL 期直接 vm->cfuncs[cf] 调用）。
 * 0xFFC1 在 [TAG_FIRST, TAG_LAST] 区间之外的独立小段，读写同高16 tag/
 * 低48 payload 的公开约定。 */
#define TAG_NATIVE 0xFFC1

/* 载荷读写：布局就是上方 TAG 注释文档化的公开约定（高 16 tag / 低 48 payload）。
 * TA 的 val_payload48/box_tag_payload 未导出，而 TAG_CLOS_ID/TAG_NATIVE
 * 的载荷就是普通整数，这里按公开约定读写，pair/string/closure
 * 一律走 val_get_car 等正式访问器，不碰指针。解释器（vm.c）与装载器
 * （main.c，字符串常量直建 HeapString）共用。 */
static inline uint64_t lpayload(Val v) { return v & 0x0000FFFFFFFFFFFFULL; }
static inline Val lbox(uint16_t tag, uint64_t payload) {
    return ((uint64_t)tag << 48) | (payload & 0x0000FFFFFFFFFFFFULL);
}

/* Canonical quiet NaN stored whenever a double NaN is boxed: its top byte is
 * 0x7F, so it sits in the float region and prints as "nan" (%g). NaN payload
 * bits are not preserved — the language never constructs NaNs with payloads,
 * and any NaN reaching the VM (0.0 / 0.0) is observably just "nan". */
#define VAL_CANON_NAN 0x7FF8000000000000ULL

/* Heap object types (stored in HeapHeader.type) */
#define HEAP_PAIR 1
#define HEAP_CLOS 2
#define HEAP_STRING 3
#define HEAP_BYTES 4
#define HEAP_RESOURCE 5 /* C 模块不透明资源的堆 header（docs/c-resource-design.md） */
#define HEAP_TUPLE 6    /* fixed-arity tuple（TAG_TUPLE 的堆本体） */

/* HeapHeader.flags bit: set while a GC copy has relocated the object; the
 * slot right after the header then holds the new address (gc_copy_obj,
 * val_converge_copy). Only observed inside a collection — fromspace and
 * chunk objects are dead afterwards. */
#define FLAG_FORWARDED 0x01

/* ---- Actor memory block layout (tuning knobs) ----
 *
 * One contiguous block per actor, holding nothing but its heap and stack:
 *
 *     low addr → [ heap ↑ ... ↓ stack ] ← high addr
 *
 * The C-callback chunk arena (gc issue #160) is deliberately NOT part of it:
 * it lives in the C stack frame of the call that needs it (CallbackArena,
 * opened by do_ccall), so no actor reserves a slice for the duration of a
 * C call it is not making. */
#ifndef TA_PROC_HEAP0
#define TA_PROC_HEAP0 512
#endif

#define MAX_PROCS (1024 * 1024)

/* Proc.recv_deadline_ms sentinel: the deadline fired while the proc was
 * blocked in recv_after (the recv_after cfunc) — the timeout won, so the
 * builtin must return nil and leave the mailbox untouched (messages arriving
 * after expiry belong to the next receive). */
#define RECV_AFTER_EXPIRED (-2)

/* ============================================================
 * Heap object structures
 * ============================================================ */

typedef struct {
    uint8_t type;
    uint8_t flags;
} HeapHeader;

typedef struct {
    HeapHeader hdr;
    Val car, cdr;
} HeapPair;

typedef struct {
    HeapHeader hdr;
    int entry; /* bytecode offset */
    int nfree;
    Val free[]; /* variable-length: captured values */
} HeapClosure;

typedef struct {
    HeapHeader hdr;
    int len;
    char data[]; /* variable-length, NUL-terminated */
} HeapString;

typedef struct {
    HeapHeader hdr;
    int len;
    uint8_t data[]; /* variable-length */
} HeapBytes;

/* Fixed-arity tuple — the flat counterpart of a cons chain. len slots are
 * fixed at construction and each is a full Val (no list tail, no sharing
 * inside): one object, O(1) field access via LOP_TUPLE_REF.
 *
 * Deliberately a heap kind of its own, not a variadic cons: `(cons a b)` must
 * stay a pair (cdr walks the list), so a 2-slot flat object can never also be
 * that pair — the two shapes need two tags, and two tags need two
 * constructors (ta.h's tag table has no spare slot for a third opinion). */
typedef struct {
    HeapHeader hdr;
    int len;
    Val slot[]; /* variable-length: len slots */
} HeapTuple;

/* ============================================================
 * C 资源值（docs/c-resource-design.md，issue #401）
 * ============================================================
 *
 * 每持有者一份堆内 header + 一份堆外 payload（可变资源本体）：header 是
 * actor 堆里的普通对象（GC 搬运、按引用透传），payload 随属主释放而 free。
 *
 * 归属只会「移交」不会「复制」：send / spawn / 投递收口把移交双方副本的
 * owner_pid 一起改写，所以同一 payload 全 VM 至多一个 owner header。于是
 * 「只有属主碰 payload」这条纪律就够安全 —— 非属主副本（发出去的旧副本）
 * 一律先被 owner_pid 挡下，永不 deref 一个可能已被属主 free 的 payload。
 * 释放后 header 的 res 置 NULL，同 header 的所有别名同时看到「已释放」，
 * double close 天然幂等，也不会 double-free。
 */

typedef struct {
    void *ptr; /* 模块私有的可变资源本体（buffer 字节 / fd / SSL* …） */
    void (*dtor)(void *);
} ResourcePayload; /* 每资源一份（不是每副本），属主释放时 free */

typedef struct {
    HeapHeader h;
    int32_t owner_pid;    /* 归属 actor：只有 owner 能读 payload */
    ResourcePayload *res; /* 指向 payload；NULL = 已释放 */
} HeapResource;

/* Message fragment (Task 2 will wire this into mailbox) */
typedef struct MsgFragment {
    struct MsgFragment *next;
    int size;
    Val root;
    uint8_t data[];
} MsgFragment;

/* ============================================================
 * Process & Scheduler
 * ============================================================ */

typedef struct VM VM;     /* forward declaration for TaFunc */
typedef struct Proc Proc; /* forward declaration for TaFunc */

/* C 模块函数：宿主把「当前进程」作为实参交给你（p），它同时是
 * val_string / ta_resource_new 的分配目标与资源归属的判定依据 ——
 * 不再有 tls_current_proc 这种隐式当前进程。 */
typedef Val (*TaCFunc)(VM *vm, Proc *p, Val *args, int nargs);

/* Module function descriptor */
typedef struct {
    const char *name;
    TaCFunc fn;
    int nargs;
} TaFunc;

typedef enum { PROC_RUNNING, PROC_WAIT_RECV, PROC_WAIT_IO, PROC_DEAD } ProcState;

/* ---- actor 元数据快照（docs/inspect-design.md §5.2/§5.5）----
 * 名字表：只存**已命名**的 actor（`vm_proc_name_set` 才建条目）。不许按 pid
 * 索引 procs_cap —— 1M actor 时那就是 8 MB 的空指针数组，而绝大多数 actor
 * 一辈子没有名字。名字本身是 strdup 的 C 串（≤ VM_PROC_NAME_MAX 字节）。 */
#define VM_PROC_NAME_MAX 32
/* `watchers` 快照的条数上限（§5.5）：Proc.watchers 无 cap，被 1000 个
 * monitor() 看着的 actor 会让一个响应在锁内无界增长。 */
#define VM_PROC_WATCHERS_MAX 32

typedef struct {
    int pid;
    char *name;
} ProcName;

/* 单个 actor 的元数据快照：调用方拿到的就是一个普通 C 结构，**锁已经在
 * VM 层取完了**（§5.1.1 的分工：lib 与服务线程不需要知道任何锁）。
 *
 * has_* 三态标志对应 §5.5 的「字段可读性」表：读它们有 data race 风险的
 * 字段只在 pin 住的状态给真值，其余状态回 0（JSON 出 null、TA 出 nil）。
 *   has_heap  → arena/heap_used/gc_trigger/gc_pending/stack_depth（WAIT_RECV/DEAD）
 *   has_wait_fd → wait_fd（仅 WAIT_IO）
 * 客户端看到 null 就知道「这个 actor 正在跑」，那不是一个一致的观测。 */
typedef struct {
    int pid;
    char name[VM_PROC_NAME_MAX + 1]; /* 空串 = 未命名（表里没有条目） */
    int state;                       /* ProcState；PROC_DEAD 的行是「槽还在」的死者 */
    int claimed;                     /* (Proc.owner != 0) —— 三态原子，不是 worker 号 */
    int mbox_count;                  /* 持 p->mbox_lock 短读（普通 int 字段） */
    int64_t mbox_bytes;              /* 原子，随便读 */
    int has_heap;
    int arena;      /* = Proc.mem_size */
    int heap_used;  /* = Proc.heap_ptr（bump top，含垃圾，不是活集） */
    int gc_trigger; /* 触发收集的 heap_ptr 阈值 */
    int gc_pending; /* 攒下的收集请求（与 gc_gate 共用一个字，位域） */
    int stack_depth; /* 已发布的栈深（Val 槽数 = -Proc.sp）；帧要走栈，不在本任务 */
    int has_wait_fd;
    int wait_fd; /* 仅 WAIT_IO：单独持 wait_lock 读出来的 */
    int64_t wait_deadline_ms;
    int64_t recv_deadline_ms; /* -1 = 未武装 */
    int watcher_count;        /* 实际拷出的条数（≤ VM_PROC_WATCHERS_MAX） */
    int watchers_truncated;   /* 真实 watcher 数超过上限 → 1 */
    int watchers[VM_PROC_WATCHERS_MAX];
} ProcMeta;

/* 单个 actor 的栈快照（§5.3/§5.4）。与 ProcMeta 同款：调用方拿到的是普通 C
 * 数据，锁已经在 VM 层取完了。frames 存的是图内 fn_id、不是名字 ——
 * fn_names/fn_names_count 只在装载期（install_frame_hooks，线程起来之前）写
 * 一次，运行期只读，所以 vm_fn_name 不需要锁、名字解析放在出锁之后做。
 * frames[0] = 叶帧（停住的那个函数），帧序与 vm_walk_stack 一致。 */
#define VM_PROC_STACK_MAX 64
typedef struct {
    int pid;
    int state;     /* ProcState；exact=0 时也给真值 */
    int exact;     /* 1 = 按 §5.3 的 pin 规则站得住的真栈；0 = 没读栈 */
    int depth;     /* frames 里的有效帧数（≤ VM_PROC_STACK_MAX；exact=0 → 0） */
    int truncated; /* 真实栈深超过上限 ⇒ 1（depth 封在 64） */
    int frames[VM_PROC_STACK_MAX];
} ProcStack;

/* The C-callback arena (issue #160): the bump allocator a running C module's
 * allocations land in while the GC gate is closed, so the managed heap stays
 * frozen and nothing needs rooting. It is opened by do_ccall in its own frame
 * — one arena per C call, on the C stack — because that is exactly how long it
 * is meaningful: a callback that allocates little never leaves it, and an actor
 * that calls no C pays for none of it.
 *
 * The first chunk's storage is `buf`, the frame's own buffer (no malloc);
 * overflow chains malloc'd chunks (TaChunk). */
#ifndef TA_CCALL_CHUNK0
#define TA_CCALL_CHUNK0 256
#endif

typedef struct TaChunk {
    struct TaChunk *next;
    int used;
    int cap;
} TaChunk;

typedef struct CallbackArena {
    TaChunk head; /* first chunk: storage is `buf`, cap TA_CCALL_CHUNK0 */
    TaChunk *cur; /* chunk being bumped: &head or a malloc'd one */
    int total;    /* bytes handed out; an exact bound for the converge copy */
    /* 窗口内创建的资源 payload 数（ta_resource_new 递增）。yield / cfunc_die
     * 收口会丢弃整条 arena 链（「链上无活对象」），而 payload 是链外 malloc，
     * 丢了就泄漏 —— 收口前查此计数，非 0 即 C 模块违规（创建资源的 cfunc
     * 必须单段返回），fatal 而非静默。docs/c-resource-design.md §6.1 */
    int resources;
    /* window flags: 0/1 — share one word */
    unsigned converge : 1; /* copy-out in progress: heap allocs bypass the arena */
    unsigned promote : 1;  /* a converge collection is running: chunk objects copy */
    uint8_t buf[TA_CCALL_CHUNK0];
} CallbackArena;

struct Proc {
    int pid;
    atomic_int state;

    /* execution context */
    int sp;          /* stack top offset (grows downward from mem end);
                      * 解释器深度（run_proc 的 vsp 寄存器）的发布视图：
                      * GC 根集扫描界（gc.c）与阻塞边界的恢复源 */
    int stack_floor; /* deepest frame ever reserved (same negative-index
                      * convention as sp). The heap-side fit checks measure
                      * against min(sp, stack_floor): a reserved-but-not-yet-
                      * pushed frame region must stay clear of the heap,
                      * because the pushes that fill it happen later
                      * (proc_stack_lo in ta_inline.h). */
    /* Set by a C function that cannot finish inline; read by do_ccall on
     * return. TA_YIELD_IO is set by vm_watch_fd/vm_yield (poller wakes it);
     * TA_YIELD_RECV by vm_yield_recv, which must be called while holding
     * p->mbox_lock — do_ccall finishes the block under that same lock. */
    int cfunc_yield;

    /* ---- 解释器恢复态："这个 proc 跑到哪了"（run_proc 的唯一入口约定）----
     *
     * proc_frame_init（建帧）发布首跑恢复点，阻塞/让出边界（recv / ccall
     * yield）发布恢复点，run_proc 因此只有「恢复」一条路径。字段内联在 Proc
     * 里而不是单独一块：proc_new 的 calloc 顺带归零，省一次分配与一个 NULL
     * 分支；1M actor RSS 门实测，内联比原来的 pid 侧表形态低 ~7 MB（独立堆块
     * 在 malloc 尺寸类里比 Proc 多出的字段还贵）。
     *
     * pc/base/cbase 是「词流/帧」的索引形态（int：域不超过 2^31，与 sp 同宽）；
     * 栈深不外存 —— 就是上面的 Proc.sp 本身（负数偏移）。发布者把它写成「重执行
     * 本条指令时要的栈深」，run_proc 直接拿它物化 vsp。无需保存实参数 —— RET
     * 指令自带操作数 k（= 本函数实参数，编译期静态），沿 base+k+1 定位 cont
     * 三槽（见 docs/backend.md）。 */
    int pc, base, cbase;
    Val acc;     /* 末参/结果交接槽：do_ccall 经它传参（CALL 语义：末参在
                  * acc，结果写回 acc），阻塞时也存这 */
    int has_acc; /* recv 阻塞不读 acc（恒 0），ccall 重入置 1 */
    const char *cfunc_die; /* cfunc 收口违规（如消息带资源）时置为原因符号名，
                            * do_ccall 返回后检出 → 发布现场、proc_die 隔离死。
                            * NULL = 无事；per-proc，由跑它的线程写，无锁 */
    uint64_t prof_last;    /* --profile：上一次采样时刻。放这不放 run_proc 局部——
                            * 跨热循环活跃的局部量会挤压解释器循环的寄存器分配
                            * （实测 +4%），与 pc/acc 同生命周期才对。 */

    /* stack + heap: one contiguous block, growing toward each other
     * low addr → [heap ↑] ... [stack ↓] ← high addr */
    uint8_t *mem;
    int mem_size;
    int heap_ptr; /* heap top offset (grows upward from 0; 0 = no objects yet) */
    Val *stk;     /* 派生缓存：== (Val *)(mem + mem_size)，槽 i 在 stk[-1 - i]。
                   * 让 RT_SLOT 少一次 load 和一次移位（生成的热循环每步十几次
                   * 槽访问）。**mem/mem_size 只能经 proc_set_mem 改**，见
                   * ta_inline.h。 */

    /* mailbox — heap-fragment message queue (thread-safe).
     * Messages live in malloc'd MsgFragment nodes OUTSIDE the process
     * heap, so send/recv never touch the target heap (GC-race free).
     * gc.c's mailbox scan is a no-op: fragments are malloc'd, hence
     * outside fromspace, so gc_copy_val() returns early. */
    MsgFragment *mbox_frag_head; /* fragment list head */
    MsgFragment *mbox_frag_tail; /* fragment list tail */
    int mbox_count;              /* number of queued messages */
    /* 排队消息的字节数（sizeof(MsgFragment) + 分片正文）。fragment 是堆外
     * malloc，所以这是这个 actor 唯一一条不受 arena cap 约束的成长路径，
     * 只有记账才看得见（'oom 报告 / 事后问「堆炸还是邮箱炸」）。写者都持
     * mbox_lock，读者（'oom 报告，可能来自别的线程）不加锁 → atomic。 */
    atomic_int_fast64_t mbox_bytes;
    pthread_mutex_t mbox_lock;

    /* selective-receive scan cursor: index of the next mailbox fragment
     * to try during an in-progress (receive ...). Reset to 0 by
     * recv_commit (matched) — preserved across a block so resumed
     * scans only inspect newly-arrived messages. */
    int peek_index;

    /* monitor watchers */
    int *watchers;
    Val *watcher_refs;
    int watcher_count, watcher_cap;

    /* net module (src/net.c): last hard-failure errno of this proc, read
     * back by net.errno(). Per-proc, not thread-local: a proc that yields
     * on EAGAIN may resume on a different worker thread, while a proc
     * runs on at most one worker at a time — so this field needs no lock
     * and always belongs to the right actor. Zeroed by proc_new. */
    int last_errno;

    /* ---- 运行所有权（多 worker 的硬点）----
     *
     * 某个 worker 在 run_proc 里跑一个 proc 时它那段 C 栈现场仍会被写
     * （ccall 的收尾写槽、arena 收敛、GC 重开）。此时别的线程**不能**把它
     * 入队 —— 两个 worker 同跑一个 proc，后到者在 proc_die 之后写 p->mem
     * 就是野指针写（运行所有权见 Proc.owner）。
     *
     * owner 是个三态原子，唤醒与持有者的握手全在它上面完成（细节见
     * scheduler.c 的 vm_wake_proc 与 worker_loop 认领处）：
     *   0  无人持有，可以直接入队
     *   1  有 worker 正在跑
     *  -1  有 worker 正在跑，且期间被唤醒过 —— 持有者收尾时再入队一次
     * 唤醒方只做 CAS(1 -> -1) 或直接入队，没有「读一个字段再写另一个字段」
     * 的窗口，所以不会丢唤醒（丢唤醒 = proc 永远睡着 = 请求挂死）。
     *
     * 另：队列里允许出现同一 pid 的冗余条目（唤醒与持有者入队交叠），出队
     * 时用 CAS 认领去重 —— 抢不到就丢掉该条目，不会执两次。 */
    atomic_int owner;

    /* I/O wait */
    int wait_fd;
    short wait_events;              /* POLLIN or POLLOUT */
    unsigned short wait_registered; /* 0/1 — lives in the pad after wait_events */
    struct Proc *wait_next;
    unsigned wait_generation;
    atomic_int_fast64_t wait_deadline_ms;
    atomic_int_fast64_t recv_deadline_ms; /* recv_after(ms): monotonic-ms deadline.
                                             < -1 (RECV_AFTER_EXPIRED): deadline fired
                                             while blocked — opcode returns nil without
                                             touching the mailbox; -1: disarmed (ms
                                             operand still on stack); >= 0: armed —
                                             scheduler wakes the proc once it passes */

    /* GC runs in place from proc_heap_alloc once the heap has outgrown
     * gc_trigger — but only while gc_gate is 0. A region that holds live
     * heap references outside the TA stack (the collector's root set) closes
     * the gate with proc_gc_enter()/proc_gc_leave(); a collection moves the
     * objects. gc_pending records a request made while the gate was
     * closed; the next proc_gc_drain() (or gate-open allocation) honours it.
     * gc_pending shares the gc_gate word (both are tiny) so the pair fits
     * in 8 bytes instead of 12. */
    int gc_trigger;   /* heap_ptr above which an allocation requests collection */
    int gc_gate : 31; /* nesting depth of not-gc-safe regions; 0 = safe to collect */
    unsigned gc_pending : 1;

    /* GC semispace (lazily allocated; sized to the collection's target
     * capacity). Released after each collection — the next one allocates a
     * fresh tospace — so an actor keeps a single resident buffer instead
     * of paying semispace's 2x forever. */
    uint8_t *gc_to;
    int gc_to_cap; /* malloc'd capacity of the gc_to buffer */
    int gc_to_size;

    /* Arena exhaustion（'oom 隔离 die）：proc_heap_alloc / proc_stack_reserve
     * 失败时先 proc_oom_mark（幂等，只报一行）；解释器在分配边界
     * （run_proc 的 RELOAD_REGS）看到标记后调 proc_oom_finish 收场 ——
     * 换新空 arena 再 proc_die('oom)，只死本 proc。
     * oom_scratch：mark→边界窗口内 alloc 的落点缓冲 —— 分配器必须继续
     * 返回可写内存（调用方紧接着写 header/payload），但产出的 Val 不会
     * 被解释器消费（边界检查先触发）；finish 时随 arena 一起释放。 */
    int oom_dying;
    void *oom_scratch;
    int oom_scratch_cap;

    /* The chunk arena (issue #160) of the C call in flight, or NULL when none
     * is: do_ccall opens it in its own frame and the callback's heap
     * allocations land there instead of the managed heap (proc_heap_alloc).
     * The pointer is therefore into the calling worker thread's stack and only
     * meaningful while that thread runs this proc — i.e. exactly between the
     * two assignments in do_ccall, which is also where every reader sits. A
     * dedicated window, NOT the gc gate: the gate also closes inside the VM
     * itself (val_deep_copy on recv/spawn, DOWN walks), whose allocations
     * belong in the heap. */
    CallbackArena *ccall;

    /* GC stress knob (TA_GC_STRESS=N): allocation countdown until the next
     * collection request on this proc (sets gc_pending, honoured like any
     * other request once the gate is open). Only touched when the knob is on. */
    int gc_stress_cnt;

    /* retired-proc free-list linkage (proc_die → vm_free) */
    struct Proc *next_retired;
};

/* mem/mem_size 的唯一写口：派生缓存 stk 必须跟着走（见 Proc 里的注释）。 */
static inline void proc_set_mem(Proc *p, uint8_t *mem, int size) {
    p->mem = mem;
    p->mem_size = size;
    p->stk = (Val *)(mem + size);
}

/* ---- 调度原语 ----
 *
 * self/spawn/send/recv/... 已不是 opcode：它们是宿主注册的裸名 cfunc，
 * 与 str.concat / file.read 同走 CALL → TAG_NATIVE → do_ccall。recv 类
 * 原语的挂起用 cfunc_yield 协议，解释器状态存在 Proc 的恢复态字段里；
 * 阻塞时 pc 不前进，唤醒后重执行同一条 CALL。opcode 本身只剩 Lisp 内核。 */

/* 图像格式版本（与 bytecode.ta write_bc 的头词严格一致）：v4 = 增加 tuple
 * 四条指令（LOP_TUPLE/TUPLEP/TUPLE_REF/TUPLE_LEN，opcode 表尾部追加）。
 * v3 = RET 双字指令（操作数 k = 本函数实参数，帧尾 cont 三槽沿 base+k+1
 * 定位；无 cargs 寄存器）。v2 = 显式 continuation 协议但 RET 单字 + VM 侧
 * cargs 寄存器，v1 = 旧双栈布局 —— 均装载即拒绝（main.c parse_unit 的
 * 版本门）。
 *
 * 写侧在 lib/bootstrap/bytecode.ta 的 bc_version_word()：这个数写在两种语言里
 * 是必然的（编译器读不到 ta.h，装载器也读不到 .ta），漏改当天就会死在
 * `make bootstrap` —— 版本门本身就是一致性门，不再另设门。
 * 与本文件顶部的 TA_ABI_VERSION 无关，两者的分工见那里的说明。 */
#define TA_BC_VERSION 4

/* ---- opcode（与 compile.ta 严格一致；解释器 vm.c + 装载器 main.c 共用） ----
 *
 * 编号只追加、绝不重编号、绝不删号：入库的 lib/bootstrap.tabc 是自举种子，
 * 里面写的就是这些编号 —— 重编号等于让种子里的每条指令指向错的语义，自举链
 * 当天就断。退休指令留具名洞（LOP_RESERVED_28 = 退休的 OP_BUILTIN 槽），
 * 新增指令追加在 LOP_COUNT 之前。
 *
 * 「与 compile.ta 的 OP_* 同号同名」由 tools/check_opcode_mirrors.py 看守
 * （make test 的 test-opcode-mirror），别指望靠人眼比对两份列表。 */
enum {
    LOP_CONST = 0,
    LOP_LOAD,
    LOP_STORE,
    LOP_LOADF,
    LOP_PUSH,
    LOP_ADD,
    LOP_SUB,
    LOP_MUL,
    LOP_DIV,
    LOP_MOD,
    LOP_LT,
    LOP_LE,
    LOP_GT,
    LOP_GE,
    LOP_EQ,
    LOP_PAIRP, /* cons? —— 编号 15 与 compile.ta 的 OP_PAIRP 同号 */
    LOP_SYMP,
    LOP_CONS,
    LOP_CAR,
    LOP_CDR,
    LOP_JIF,
    LOP_JUMP,
    LOP_CALL,
    LOP_TCALL,
    LOP_RET,
    LOP_MAKE_CLOSURE,
    LOP_GLOBAL,
    LOP_RESERVE,
    /* retired OP_BUILTIN slot: kept so v4 opcode numbering (and every
     * compiled image produced before this change) stays parseable. The
     * interpreter rejects an encounter with a clear error instead of
     * jumping through a NULL dispatch entry. */
    LOP_RESERVED_28 = 28,
    /* 融合指令：x + PUSH 一条发完（实参传递形态，compile.ta fuse pass
     * 生成，两边同步加）。操作数与原指令一致，语义 = 原指令 + proc_push。 */
    LOP_LOADP,
    LOP_CONSTP,
    LOP_GLOBP,
    /* 融合比较+条件跳转：a = 栈顶（左操作数），b = acc（右操作数），弹 a，
     * 真跳 W[pc+1] / 假跳 W[pc+2]（JIF 同款双目标）。compile.ta fuse pass
     * 对 if <cmp> 形态生成（IIfP），语义 = IOp(cmp) + JIF，两边同步加。 */
    LOP_JIF_LT,
    LOP_JIF_LE,
    LOP_JIF_GT,
    LOP_JIF_GE,
    LOP_JIF_EQ,
    /* 立即数操作数形态（lib/bootstrap/compile.ta 发）：右操作数是指令内嵌
     * 的 int 立即数，不再经过量池。与源指令同语义，只是省掉一次
     * g_consts 依赖 Load——真正收益是把它身后的跳转/算术并成一条，少一
     * 次派发。词宽 = long（64 位），任意 TA int 可内嵌，无范围回退。
     * 只留实测流量最集中的四条：算术 ADD/SUB、比较 EQ、const 内嵌；其余形态
     * （MUL/DIV/MOD_I、JIF_LT/LE/GT/GE_I、CONSTP_I）在基准与真实负载里的
     * 流量占比都不到 8%，不值得各自的 opcode 面积（数据见 PR 说明）。
     * 与 compile.ta 的 OP_* 常量严格镜像，两边必须同步改。 */
    LOP_CONST_I, /* = OP_CONST_I */
    LOP_ADD_I,
    LOP_SUB_I,
    LOP_JIF_EQ_I, /* JIF_EQ 的立即数版 */
    /* tuple 四条（compile.ta 的 OP_TUPLE 等同步镜像）。与 cons 的关系是
     * 「扁平定长」对「二元链」：tuple 不是 variadic cons，两条指令各自独立
     *（理由见 HeapTuple 的注释）。
     *   TUPLE n   两字：栈顶 n-1 个实参 + acc（最后一个），造 HeapTuple，
     *             装载后 acc = 元组，弹掉那 n-1 个；n == 0 就地造空元组。
     *   TUPLE_REF 单字二元：a = 栈顶（元组），b = acc（下标，int），弹 a，
     *             acc = slot[b]；越界按 tupleref 隔离死亡（不静默给 nil）。
     *   TUPLEP    单字一元：acc = 是否 tuple。
     *   TUPLE_LEN 单字一元：acc = slot 数。 */
    LOP_TUPLEP,
    LOP_TUPLE,
    LOP_TUPLE_REF,
    LOP_TUPLE_LEN,
    LOP_COUNT
};

#define MAX_CFUNCS 512

/* worker 池上限（vm_run 钳制；句柄在 VM 结构里，须编译期定长） */
#define TA_MAX_WORKERS 64

/* Stringify a sanitizer tag macro (TA_MOD_TAG=tsan → "tsan") for use in
 * module paths: sanitizer builds load lib/http_tsan.dylib etc. */
#ifdef TA_MOD_TAG
#define TA_MOD_TAG_STR_(x) #x
#define TA_MOD_TAG_STR(x) TA_MOD_TAG_STR_(x)
#else
#define TA_MOD_TAG_STR(x) ""
#endif

/* 名字 → 下标的开放寻址表（线性探测；条目存宿主数组下标，-1 = 空；
 * cap 是 2 的幂，0 = 未建 —— OOM 时退化回线性扫描，正确性不变只是慢）。
 * 实现只有一份（api.c）：symbol intern 与 cfunc 按名解析共用。 */
typedef struct {
    int32_t *slots;
    int cap;
} NameHash;

/* trace sink（src/trace.c 定义本体）；VM 只持 opaque 指针 */
typedef struct TraceQueue TraceQueue;
typedef struct TraceSink TraceSink;

struct VM {
    Proc **procs;
    int procs_count, procs_cap;
    Proc *retired; /* dead procs deferred to vm_free (proc_die list) */

    /* 名字表（§5.2 / §7-10）：只存已命名 actor，pid 索引的开放寻址哈希
     * （api.c 私有实现；空槽 name == NULL，cap 是 2 的幂，0 = 没建表 = 0
     * 字节）。cap 随已命名数增长，不按 procs_cap 预分配 —— 1M actor 时那就是
     * 8 MB 空指针数组，而绝大多数 actor 一辈子没有名字。
     * 由 procs_lock 保护 —— proc.list / proc.info / proc_die 的删条目本来就在
     * 那个临界区里，不另立一把锁（也就不会给锁图加边）。条目在 proc_die 清槽
     * 的同一段持锁区里删（长跑 lifetime 下不涨），vm_free 清表兜底。 */
    ProcName *proc_names;
    int proc_names_count, proc_names_cap;

    int *runq; /* ready queue (pid array, circular buffer) */
    int rq_head, rq_tail, rq_cap;
    atomic_int rq_count;
    /* 停在 rq_cond 上的 worker 数（持 rq_lock 读写）。runq_enqueue 据此跳过
     * 无人等的 signal —— 饱和时（worker 全在跑）没人等，那次 signal 在 macOS
     * 上仍是一次 psynch 系统调用，每入队一次白花一次。 */
    int rq_waiters;

    atomic_int next_pid;
    atomic_int next_ref; /* monitor ref counter */

    /* ---- .tabc 图像态（装载侧 main.c 装载期写入，run 期间只读；vm_free
     * 释放）。此前经 vm.c 的 extern“装载接缝”消费的五个量，收进 VM 结构
     * 体：图像生命周期 = VM 生命周期，所有权单一。 ---- */
    long *words;                        /* 整数词流 */
    long *fn_entry, *fn_args, *fn_maxd; /* 函数表：入口偏移 / 参数个数 / 最大栈深 */
    Val *g_consts; /* 全局常量表（#278）：字符串 payload malloc 直建、永不搬移 */
    long nconsts;  /* g_consts 长度（vm_free 释放字符串 payload 用） */
    int fn_count;  /* 图内 fn 数（= 装载期 nfns；prof.c 按 [0,fn_count) 枚举） */
    int main_pid;  /* pid of main() process; -1 if none */
    atomic_int main_dead;    /* set when main() exits — triggers shutdown */
    atomic_int main_crashed; /* set when main() dies abnormally (reason !=
                                nil) — makes the host exit non-zero */
    /* entry 生命周期：run_proc 在 entry RET 时置 entry_done + exit_val，
     * worker_loop 据此收场、main 打印（与 main_pid 同法：随 vm_new 归零）。
     * 原子：多 worker 下由一个 worker 写、其余 worker 读。 */
    atomic_int entry_done;
    Val exit_val;

    /* Per-fn_id name table (NULL entry = unnamed entry fn, profiler falls
     * back to "fn#<id>"). Filled by the host at image load (tavm
     * install_frame_hooks) with display names: qual_prefix hashes removed,
     * lambdas named from their MAKE_CLOSURE parent. Used by prof.c /
     * crash report. */
    char **fn_names;
    int fn_names_count, fn_names_cap;

    /* 图像特定的栈行走（CRASH 报告 / profiler 的共享路径经 vm_walk_stack
     * 分发）。NULL = 图像未装载（vm_walk_stack 返回 depth 0）。tavm 装载
     * .tabc 时注册自己的：调用帧在 Proc 栈上，返回的 fid 索引该图
     * 的 fn 表（与上面 fn_names 的下标对齐——tavm 装载 .tabc 时同步填充）。 */
    int (*walk_stack)(const VM *vm, const Proc *p, int *out, int max_depth);

    /* symbol table — appended at load time AND interned on worker
     * threads at runtime (str.to_sym, DOWN payloads); guarded by
     * sym_lock. Readers go through vm_symbol_name(), which takes that
     * same lock: symbols[] and sym_count are two independent words, so
     * an unlocked reader can pair a stale array pointer with a newer
     * count (out-of-bounds read of the retired array) or see the count
     * bumped before the new name pointer is visible. */
    char **symbols;
    int sym_count, sym_cap;
    /* intern 的 O(1) 路径（编译器逐 token intern，线性 strcmp 扫描曾占
     * 编译期 ~90%）。增长走「新建-替换-退役」——读者持有的旧表始终完整
     * 有效。 */
    NameHash sym_index;

    /* C function registry */
    struct {
        char *name;
        TaCFunc fn;
        int nargs;
    } cfuncs[MAX_CFUNCS];
    int cfunc_count;
    /* cfunc 按名解析的 O(1) 路径（每次 CCALL 都要解析）：与 sym_index
     * 同一份实现、同一套语义（重名保首见 = 线性扫描 first-match）。 */
    NameHash cfunc_index;

    /* Module registry */
    TaFunc **mod_funcs; /* per-module function arrays */
    int *mod_nfuncs;    /* per-module function counts */
    char **mod_names;   /* module names */
    int mod_count, mod_cap;
    /* Prefix of the registry holding the statically registered C modules of
     * host_init（num/vm；net/timer/cov 已下沉为 dylib-backed 词条，
     * 见 api.c is_builtin_module）. Frozen by vm_seal_host_modules;
     * vm.is_builtin_module answers only about this prefix, so a lazy dylib
     * that dlopens later cannot change the answer (see api.c). */
    int host_mod_count;

    /* Threading infrastructure */
    /* Trace sink（src/trace.c）：每 worker 一条 SPSC 字节队列，vm_run
     * 起线程前分配；sink 由 TA 显式 set_sink 打开（默认 NULL = 关闭）。
     * 热路径只经 TLS 队列指针 + queue->sink 空判，不碰 VM。 */
    TraceQueue **trace_queues;
    int trace_queues_count;
    TraceSink *trace_sink;
    atomic_int active_procs;
    atomic_int recv_armed; /* procs with an armed recv_after() deadline;
                              lets deadline scans skip entirely when 0 */
    pthread_mutex_t rq_lock;
    pthread_cond_t rq_cond;
    pthread_mutex_t procs_lock; /* protects vm->procs[] access */
    pthread_mutex_t wait_lock;  /* protects event-driven wait list */
    atomic_int wait_count;      /* size of the wait list; mirrors wait_head
                                   length so O(1) checks replace O(n) walks
                                   (sched idle loops poll this) */
    Proc *wait_head;

    /* timer 模块（lib/timer.dylib）向 poller 的反向注册：懒 dylib 无法被
     * core 静态调用，vm_load_self 时装入。NULL = 本进程未引用 timer.*
     * （poller 跳过死线扫描）。签名与原 timer_next_deadline_ms /
     * timer_fire_expired 一致（-1 = 无挂起死线）。 */
    int64_t (*timer_deadline_hook)(VM *vm);
    void (*timer_fire_hook)(VM *vm, int64_t now_ms);

    pthread_mutex_t sym_lock; /* protects vm->symbols/sym_count/sym_cap
                               * — writers (interning) and readers
                               * (vm_symbol_name) both take it */

    /* Buffers displaced by realloc while other threads may still hold
     * previously published pointers into them (words, fn_names,
     * symbols — see tavm link_unit / vm_intern_symbol). The .tabc
     * image tables (vm->words / fn_entry / fn_args / fn_maxd /
     * g_consts) are written once at load time, before any Proc runs,
     * and stay owned by the VM struct (freed in vm_free).
     * Append-only, so stale pointers stay semantically valid; the old
     * allocations are kept alive until vm_free instead of being freed
     * by realloc. */
    void **retired_bufs;
    int retired_count, retired_cap;
    pthread_mutex_t retired_lock; /* retired_bufs is touched under
                                   * sym_lock (interns) AND procs_lock
                                   * (module append) — needs its own */
    /* 收场（退出）标志。写它的地方只有一处：scheduler.c 的
     * vm_request_stop()（置 stop + broadcast rq_cond 唤醒所有 worker +
     * 唤醒 io poller 退出 poll）。谁先满足收场条件谁就调它，其余 worker
     * 每轮开头读 stop 退出 —— 「单一决策者 + 广播」，没有第二套语义。 */
    atomic_int stop;
    /* 忙窗口计数：已经出队、正在跑某个 proc 的 worker 数。收场判据与死锁
     * 判据都需要它 —— 「runq 空」不等于「没人有活干」，别的 worker 手里的
     * proc 还没跑完时 rq_count 就是 0。worker 出队前加、跑完后减，封住
     * 「出队与跑完之间」这个假空窗。 */
    atomic_int busy_workers;
    /* entry 终止后的排空片计数（上限见 scheduler.c 的 DRAIN_QUANTA）：
     * 让「已投递、已入队」的消息跑完再收场，但排空必须有界（无限自旋的
     * actor 会永远再入队）。语义是「全局还能再跑几片」，所以必须是 VM 级
     * 共享计数 —— 老宿主实现（main.c:357 的 sched 局部 static）每 worker
     * 一份，多 worker 下各自数到上限 = 收场提前 N 倍。 */
    atomic_int drain;
    /* worker 池大小。CLI 宿主默认机器在线核数（src/main.c host_nworkers），
     * NWORKERS 可覆盖（含显式 1，用于依赖单 worker 调度顺序的测试）；VM 库形态
     * 初值 1，由宿主自行设置。vm_run 里 nworkers 个 worker = 本线程 + 另建
     * nworkers-1 条线程，<=1 时一条都不建 —— 单线程不是平行分支，只是池大小为 1。 */
    int nworkers;

    /* I/O poller wake pipe (multi-thread mode only). An arm site writes a
     * byte so an io_poller already blocked in poll() with the lazy 100ms
     * cap re-scans and adopts a newly armed recv_after/wait deadline
     * immediately instead of waiting out the cap. Both ends are -1 in
     * single-thread mode, where the run loop re-scans its own deadlines
     * before polling and no wake is needed. */
    int wake_pipe_r, wake_pipe_w;

    /* 延迟关闭队列：worker 线程不得直接 close() 挂在 poller wait 表上的
     * fd（macOS close() 会等在途 poll 引用 → close-vs-poll 死锁）；fd 在
     * 此记账，由 poller 线程在 poll() 返回后执行真正的 close()。与
     * wait_head 同锁（wait_lock）。 */
    int *defer_close_fds;
    int defer_close_len, defer_close_cap;
    /* close 完成通知：vm_close_fd 阻塞等待 poller 真正执行 close() 后再返回，
     * 保持 net.close 的同步语义（返回即 fd 已关 → 陈旧读必得 EBADF）。 */
    pthread_cond_t defer_close_cv;

    /* io poller 线程句柄（vm_poller_start / vm_threads_stop 管理） */
    pthread_t io_thread;
    int io_thread_started;

    /* worker 池句柄（不含调用方线程）：join 责任只在主线程一处 ——
     * vm_run 收尾（vm_threads_stop）。 */
    pthread_t workers[TA_MAX_WORKERS];
    int workers_created;
    /* 退出漏斗（#638，src/main.c poller_join_at_exit）的收尾状态。两个
     * 位图按 workers[] 下标编位（TA_MAX_WORKERS ≤ 64，用 ULL）：
     *  - workers_done_mask：该 worker 不再跑 proc（worker_thread_entry 正常
     *    返回时置位；进漏斗的 worker 由漏斗登记）。vm_threads_stop 等全量
     *    done 之后才决定 join 谁 —— 此后不可能再有新的漏斗进入者，skip
     *    判据才是确定性的；否则快照读到 0 可能只是登记未发生，join 到一
     *    个在漏斗里等 threads_join_done 的线程会永等（评审 A5）。
     *  - exiting_mask：该 worker 在退出漏斗里（活着但永不返回 loop），
     *    join 跳过；进程退出检查只报 finished-unjoined，活着的它不报。
     *  - exiting：漏斗赢家已产生。赢家是唯一被放行继续自己 exit() 链的
     *    线程（最终 _exit 它自己的 code）；输家留在漏斗里等进程消失，
     *    不抢退出码。
     *  - main_tid：宿主主线程身份（vm_new 烙定）。join 只在主线程做
     *    （vm_threads_stop 的不变量），漏斗用它分辨主线程分支（无论输赢
     *    都自己收尾）与 worker 分支（登记 + 等 threads_join_done 放行）。 */
    atomic_ullong workers_done_mask;
    atomic_ullong exiting_mask;
    atomic_int exiting;
    atomic_int threads_join_done;
    pthread_t main_tid;

    /* Sampling profiler (src/prof.c). SIGUSR2 attach publishes prof/prof_on
     * mid-run from one worker while the other workers sample at budget
     * boundaries: relaxed loads for the flag, release/acquire for the pointer
     * (a worker that sees the flag must see a fully built ProfState). When
     * off, the hot loop pays ~zero. */
    atomic_int prof_on;
    _Atomic(struct ProfState *) prof;
    /* TA_PROF=1 中途抓火焰图：--profile 开了采样（prof_init）之后，这个
     * cfunc（prof.dump）才可用；缺省 0 = 未武装，dump 返回 -1。attach 也会
     * 从 worker 置位，故用原子（relaxed：布尔语义）。 */
    atomic_int prof_live_armed;
    /* SIGUSR2 attach：handler 只置这个原子标志（async-signal-safe），
     * worker_loop 顶部与 trace 消费点同一位置认领消费。请求文件路径由
     * 宿主 env 给出（TA_PROF_REQ），dump 输出名前缀同源。0 = 无请求。 */
    atomic_int prof_dump_req;
    /* 分配采样的档位（§5.8.1）：一次样本 = arena bump 跨过一个 2^shift 字节
     * 的档。0 = 关（初值）；置位只发生在 inspect 的 prof.start 被 worker 认领
     * 时（prof_arm_kinds），清零在 prof.stop。采样侧是 relaxed 读 ⇒ 改档那一
     * 刻最多多记/漏记一档（与 prof_on 同一容忍度，§7-22）。热路径只读这个
     * 原子（ta_alloc_prof_on），不碰别的字段。 */
    atomic_int alloc_prof_shift;
    /* inspect 的 prof.start 投递槽（§5.6）：服务线程（lib/inspect.c）把
     * InspectProfReq* 存进来就回包（fire-and-forget），worker 在 worker_loop
     * 顶部 atomic_exchange 认领并执行武装 —— prof_arm/prof_init 只准在 worker
     * 正常上下文调。0 = 无请求；指针装进 uintptr_t 是为了让它是个原子。
     * 谁认领谁 free：结构体与其中的 dir 都归认领者。exchange 到它的有三处 ——
     * worker_loop 顶部（正常武装）、lib/inspect.c 的 prof.stop（收口一份还没被
     * 认领的 start：客户端说停了就不许它随后生效）、src/api.c 的 vm_free（进程
     * 收场兜底）。三处都只 free 自己不武装。 */
    atomic_uintptr_t inspect_prof_req;
    /* 内省模块（懒 dylib）的收场钩子：serve / serve_unix 成功时装入，stop 时
     * 自清；NULL = 未起过服务（钩子要 join 的服务线程不是 worker 池线程，
     * 进程退出漏斗不等它）。main.c 在收尾打印前无条件调一次，vm_free 第一
     * 句再兜一次（幂等）。 */
    void (*inspect_stop_hook)(VM *vm);
    /* 最近一份 'oom 报告（TA_OOM_REPORT_MAX 字节的文本 + 长度 + 截断标记 +
     * 墙上钟；结构体在 api.c 私有）。只有 'oom 收场路径写、内省读，热路径
     * 一次都不碰。oom_mutex 是叶锁（持它期间不取别的锁）。⚠️ vm_new 是
     * calloc ⇒ 全零 mutex 在 macOS 上 lock 是 UB，必须显式 init。 */
    void *oom_report;
    pthread_mutex_t oom_mutex;
};

/* Actor primitive cfuncs (src/builtin.c); called from ta_host_init. */
void vm_register_actor_primitives(VM *vm);

/* cfunc 挂起原因：do_ccall 在 C 函数返回后据此发布阻塞现场。 */

typedef enum { TA_YIELD_NONE = 0, TA_YIELD_IO, TA_YIELD_RECV } TaCfuncYield;

/* ============================================================
 * C API — lifecycle
 * ============================================================ */

VM *vm_new(void);
void vm_free(VM *vm);

/* loading */
void vm_register(VM *vm, const char *name, TaCFunc fn, int nargs);
void vm_register_module(VM *vm, const char *name, TaFunc *funcs, int nfuncs);
/* Freeze the registry's host prefix: everything registered so far is a
 * statically linked C module of host_init. Call once, when host_init is
 * done, before any file is loaded. */
void vm_seal_host_modules(VM *vm);
/* 该模块在冻结前缀里吗（= host_init 静态注册的纯 C 模块）。mod 指向
 * "<mod>.<fn>" 的模块部分，mod_len 是它的长度。见 api.c 的实现注释：
 * 判据不能用整个注册表，否则答案随装载顺序变。 */
int vm_host_module_registered(VM *vm, const char *mod, int mod_len);
int vm_find_cfunc(VM *vm, const char *name);

/* execution */
void vm_poller_start(VM *vm);
void vm_threads_stop(VM *vm);

/* 解释器本体（src/vm.c）：每次跑一片后返回下面三个码之一，entry RET 置
 * vm->entry_done + exit_val。唯一调用者 = 运行循环（scheduler.c 的
 * worker_loop），它按返回码决定是否重新入队 —— 解释器自身永不入队
 * （MT 硬点 a：入队即发布，发布后不得再触碰 p）。恢复态内联在 Proc 里
 * （见 Proc 的恢复态字段组），随 Proc 生死，无侧表。 */
#define R_DIED 0 /* proc 终止（entry RET = 程序结束；子 proc RET = 退休） */
#define R_BLOCKED 1 /* 已阻塞（recv 登记 WAIT_RECV / WAIT_IO），等投递或 io poller 唤醒 */
#define R_YIELD 2 /* 预算耗尽（= profiler 采样边界）：state 仍 RUNNING，调用者重新入队 */
int run_proc(VM *vm, Proc *p);

/* 运行循环（src/scheduler.c）：起 io poller、把 entry 入 runq、跑
 * worker_loop，收尾停 poller。宿主 main 只调它一次。 */
void vm_run(VM *vm, Proc *entry);

/* 进程级报错出口：打 "tavm: <msg>" 后 exit(1)（定义在 src/vm.c）。 */
_Noreturn void fatal(const char *msg);

/* stack walking & fn-name resolution — shared by the sampling profiler
 * (prof.c) and the crash report (proc_die in scheduler.c). vm_walk_stack
 * fills out[] leaf..root (current fn first) and returns the depth; tavm
 * registers a walk_stack hook for its own frame graph. vm_fn_name returns
 * the name from fn_names, or NULL if unknown. */
int vm_walk_stack(const VM *vm, const Proc *p, int *out, int max_depth);
const char *vm_fn_name(const VM *vm, int fid);

/* yield API — lets C functions (e.g. net I/O) suspend the current proc
 * without polluting the value space or intruding into opcode logic. */
void vm_watch_fd(VM *vm, Proc *p, int fd, short events);
void vm_yield(VM *vm, Proc *p);
/* Block on the mailbox. Call while holding p->mbox_lock;
 * do_ccall publishes the resume point + PROC_WAIT_RECV under that lock and
 * unlocks it, so mbox_deliver cannot miss the wakeup. */
void vm_yield_recv(VM *vm, Proc *p);
/* Wake the I/O poller so it re-scans deadlines/fds while blocked in poll()
 * (multi-thread mode only; a no-op in single-thread mode). */
void vm_wait_register(VM *vm, Proc *p);
int vm_wait_count(VM *vm);
void vm_wait_unregister(VM *vm, Proc *p);
void vm_wake_poller(VM *vm);
/* 收场唯一决策点：置 stop + broadcast + wake poller（scheduler.c 注释）。
 * 导出给宿主退出漏斗（main.c poller_join_at_exit，#638）：worker 线程
 * 发起的 exit 要先发布停机，主线程的 vm_run 收尾才走得起来。 */
void vm_request_stop(VM *vm);
/* 本线程的池槽号（workers[] 下标；主线程 / 非池线程 = -1）：退出漏斗
 * 用它把「我在漏斗里」登记进 exiting_mask / workers_done_mask。槽号是
 * 线程出生即定的身份（TLS），与 workers_created 的发布时序无关。 */
int vm_current_worker_slot(void);
/* 信号 → 停机的交接（issue #624）：信号处理器只调 vm_signal_mark()（写一个
 * volatile sig_atomic_t，C 标准钦定的 async-signal-safe 访问——atomic 内建
 * 会被 TSAN 等插桩进运行时抢锁，见 scheduler.c g_signal_stop 的注释）；置
 * stop 的决策由正常线程经 vm_signal_pending() 看到标志后交给
 * vm_request_stop()。标志单调 0→1，唯一清零点是无并发的 vm_signal_reset()
 * （run_reset 收尾）。 */
void vm_signal_mark(void);
void vm_signal_reset(void);
int vm_signal_pending(void);
/* 关闭 fd 并唤醒所有挂在该 fd 上的 proc（PROC_WAIT_IO, wait_fd==fd）：
 * net_close 等资源关闭方统一走这里，不许裸 close（见 scheduler.c）。 */
void vm_close_fd(VM *vm, int fd);
/* procs_lock 下的短锁读（见 scheduler.c proc_lookup）：poller 线程等
 * worker 之外的上下文必须经此读 procs[]，不能裸读指针数组。 */
Proc *vm_proc_lookup(VM *vm, int pid);

/* ---- actor 元数据（§5.2）：加锁在内，调用方拿到的是普通 C 数据 ---- */

/* 名字表写入（≤ VM_PROC_NAME_MAX 字节，超长截断；重复命名 = 覆盖并 free 旧串）。
 * 返回 0 成功；-1 = 没有这个 pid（槽为空）—— 名字没有意义，静默忽略。 */
int vm_proc_name_set(VM *vm, int pid, const char *s, int len);
/* 删条目。**调用方必须已持 procs_lock**（proc_die 在清槽那个临界区里调）；
 * 不存在 = no-op。 */
void vm_proc_name_clear(VM *vm, int pid);
/* 把名字拷进调用方的栈缓冲（容量 VM_PROC_NAME_MAX + 1）；无名字 → 空串。
 * 崩溃报告路径用它：名字表里的裸指针**只在持 procs_lock 的临界区内有效**
 * （表会 realloc、条目会被别的线程 free），拿出去打印就是 UAF。 */
void vm_proc_name_copy(VM *vm, int pid, char *out);

/* 槽位分页枚举：offset/limit 都是**槽下标**语义，不是行序号。一次调用只扫
 * 一批（≤ VM_PROC_SCAN_BATCH(=64) 个槽、单临界区），把非空槽的 pid 拷出去
 * （拷 pid 不拷 Proc*：出锁之后 Proc 指针就可能被清槽并 free）。out_pids 至少
 * max 个元素。
 * out_next = 下一条要扫的槽下标；扫到底回 -1（对应 JSON 的 next_offset:null）。
 * 返回写进 out_pids 的 pid 个数（槽非 NULL 就列，state 可以是 dead）；少于
 * max 而 out_next >= 0 是正常的（这一批没那么多非空槽），调用方接着翻。 */
#define VM_PROC_SCAN_BATCH 64
int vm_proc_scan(VM *vm, int offset, int max, int *out_pids, int *out_next);

/* 单个 actor 的元数据快照（字段可读性照 §5.5 的表，越权字段置 has_* = 0）。
 * 返回 1 = 有值，0 = 槽为空（从来没有 / 已清槽）。 */
int vm_proc_meta(VM *vm, int pid, ProcMeta *out);

/* 单个 actor 的栈快照：pin 规则严格照 §5.3 那张表 ——
 *   WAIT_RECV：持 procs_lock 核槽 == p → 取 p->mbox_lock → 复核 state → 走栈；
 *   DEAD（槽还在）：持 procs_lock 核槽 == p → 直接走栈（不拿 mbox_lock）；
 *   WAIT_IO / RUNNING：不读栈（exact=0、depth=0，state 给真值）。
 * 锁只按既有边 procs_lock → mbox_lock 取，不碰 wait_lock；一次只走一个 proc。
 * 返回 1 = 槽里有 actor，0 = 槽为空（与 vm_proc_meta 同口径）。 */
int vm_proc_stack(VM *vm, int pid, ProcStack *out);

/* 单个 actor 的堆直方图快照（§5.3 的「读 arena 的那几个命令走同一套 pin」）：
 *
 * 两个数据结构是 gc.c 那个纯读 walker 的进出参数（§5.2），放在这里是因为
 * 快照结构直接用它们。
 *   HeapBucket：下标 = HeapHeader->type - 1（HEAP_PAIR..HEAP_TUPLE）
 *   HeapTop   ：最大的那几个对象；preview 是正文前缀（只留可打印 ASCII，
 *               长度已 clamp 到对象自己的正文长度 —— 与崩溃报告同口径）
 * 只有 pin 得住的状态（WAIT_RECV / DEAD）才走堆 —— 判据、锁、临界区与
 * vm_proc_stack 逐个相同（同一把 procs_lock，WAIT_RECV 再取 mbox_lock 复核，
 * DEAD 不拿 mbox_lock），所以「什么时候能读 p->mem」只有一份判断。
 * 预算（对象数 / 字节）任一到就停 ⇒ truncated=1：看一眼堆不许把别人的
 * mbox_lock 攒几百毫秒（§5.4 的锁粒度纪律）。 */
typedef struct {
    int objs;
    int bytes;
} HeapBucket;
#define HEAP_PREVIEW_MAX 44 /* 预览前缀上限（与 heap_preview 同口径） */
typedef struct {
    int type, size, off;
    char preview[HEAP_PREVIEW_MAX + 1];
} HeapTop;

#define VM_PROC_HEAP_TOP_MAX 32
typedef struct {
    int pid;
    int state;     /* ProcState；exact=0 时也给真值 */
    int exact;     /* 1 = 按 §5.3 pin 住、走完了堆；0 = 没走堆（桶与 top 全 0） */
    int truncated; /* 撞预算 / walker 在脏对象上停住 ⇒ 1 */
    int top_count; /* top 里的有效条数（≤ VM_PROC_HEAP_TOP_MAX） */
    HeapBucket by_type[HEAP_TUPLE];
    HeapTop top[VM_PROC_HEAP_TOP_MAX];
} ProcHeap;
int vm_proc_heap(VM *vm, int pid, ProcHeap *out);

/* 进程级计数快照（§5.5 的 vm.stats 里「一个数说清」的那几项）。
 * procs_count 是普通 int（两个写者都在 procs_lock 下），所以在 VM 层那把锁
 * 里读出来；procs_cap / nworkers 建完不变；其余是原子。
 * mbox_bytes_total 不在本结构：它没有 VM 级字段，要扫全表累加
 * （与 heap.stats 同一趟），累加函数在库层。 */
typedef struct {
    int active_procs;
    int procs_count;
    int procs_cap;
    int busy_workers;
    int nworkers;
    int rq_count;
    int wait_count;
} VmStats;
void vm_stats(VM *vm, VmStats *out);

/* scheduler API — process lifecycle, mailbox, run queue (scheduler.c) */
void runq_enqueue(VM *vm, int pid);
int runq_trydequeue(VM *vm);
Proc *proc_new(VM *vm);
/* 建帧：物化首帧帧头（fn 槽 + 实参 nil + cont 区 3 nil）、floor 记 1+maxd，
 * 并把首跑恢复点（pc/base/cbase）发布进 Proc 的恢复态字段 —— spawn 与 entry
 * 共用，run_proc 只剩恢复路径。fnval = 子 proc 的闭包（entry 传 nil）。 */
void proc_frame_init(VM *vm, Proc *p, int fnid, Val fnval);
/* spawn 的共用前半程（字节码 cfunc 与原生 rt_b_spawn 同一份）：
 * 闭包值 → 入口 fnid、建子 proc、闭包整体深拷进子堆、移交资源归属。
 * 子未建帧、未入队 —— 帧形状归后端（vm->fn_entry / rt_resume），调用方铺帧
 * 后自己 enqueue。返回 0 时 out_* 有效；-1 = 收口违规（docs/c-resource-
 * design.md §4），子已 proc_die、从未入队，报告由调用方按自己的协议出。
 * 非闭包实参是编译期不可达的表示错误 —— 这里 fatal（不返回）。 */
int proc_spawn_begin(VM *vm, Proc *parent, Val clos, Proc **out_np, Val *out_owned, int *out_fid);
void proc_die(VM *vm, Proc *p, Val reason);
/* arena 竭尽收场（'oom）：解释器边界检测到 oom_dying 后调用 —— 出真实
 * 栈快照、释放旧 arena（含归属资源与 oom_scratch）、换新空 arena、
 * proc_die('oom)。只死本 proc。 */
void proc_oom_finish(VM *vm, Proc *p);
/* 投递收口（docs/c-resource-design.md §4）：返回 0 = 入队成功（含资源时
 * 归属已移交 target）；-1 = 消息带资源但校验不过（self-send / 非属主 /
 * 重复 payload / 无 proc 上下文），消息未入队、归属不动 —— 调用方把
 * 违规映射成进程隔离错误（cfunc_send），其余调用点消息无资源、不可达。 */
int mbox_deliver(VM *vm, Proc *sender, Proc *target, Val msg);
/* 摘下邮箱第 idx 个 fragment（0 = 头）的指针手术本体 —— tail / count /
 * mbox_bytes 的维护只此一份，*调用方须已持 p->mbox_lock*。不加锁的
 * 摘头（mbox_pop / mbox_pop_cfunc）走 scheduler.c 内部包装。 */
MsgFragment *mbox_detach_locked(Proc *p, int idx);
/* 丢弃邮箱里未投递的 fragment（连同其中的资源）：proc_die / vm_free 用 */
void mbox_drain(Proc *p);
Val mbox_pop(Proc *p);
/* mbox_pop 的 cfunc 形态：调用方已在 do_ccall 的 chunk arena 里，不能
 * proc_reserve_heap（它会收集，而 arena 里的 C 局部变量不是根）。深拷
 * 直接落 chunk，由 do_ccall 收敛进堆。 */
Val mbox_pop_cfunc(Proc *p);
/* Message fragment serialization (timer.send_after snapshots the message
 * into malloc'd memory so it survives the caller's heap collections).
 * has_res（可为 NULL）回传「树里是否含资源」，投递路径据此跳过校验快路径。 */
Val frag_copy(MsgFragment *f, Val root);

/* profiler API (prof.c) — reduction-boundary sampling, --profile flag */

/* 一条采样的表项（§5.6）：frames[0] 是**叶帧**（vm_walk_stack 的产出序，
 * 与 ProcStack 同口径），输出时才反转成根→叶。两个权重共用一行表项：
 * CPU 记 weight_ns（ns），分配记 weight_bytes（字节，§5.8.1）。 */
typedef struct {
    int *frames;
    int depth;
    uint64_t weight_ns;     /* CPU 权重：这条栈累计的块时长 */
    uint64_t samples;       /* CPU 样本数 */
    uint64_t weight_bytes;  /* 分配权重：这条栈累计 (b1-b0) << shift 字节 */
    uint64_t samples_alloc; /* 分配样本数 */
} ProfEntry;

/* 一份「拷表」快照（§5.6）：prof_snapshot_take 在 ps->lock 内一次拷齐，
 * 之后写盘、排序、取名全在锁外 —— 等锁窗口从「整个写盘时长」缩到「拷表」。
 * entries 是深拷贝（每条 frames 各自 malloc），归 prof_snapshot_free 释放；
 * 快照不排序（排不排、按哪个权重排是渲染与 top 各自的事）。 */
typedef struct {
    ProfEntry *entries;
    int count;
    uint64_t total_ns;    /* CPU 的 endValue（/1000）与 top pct 的分母 */
    uint64_t total_bytes; /* 分配的 top pct 分母：两张图各算各的（§5.5） */
    uint64_t total_samples;
    uint64_t total_alloc_samples;
    uint64_t wall_start_ns; /* 摘要里 wall 覆盖时长的起点 */
} ProfSnapshot;

void prof_init(VM *vm, const char *out_path); /* out_path base, NULL = "profile" */
void prof_finish(VM *vm);                     /* dump + free; idempotent */
void prof_collect(VM *vm, Proc *p, uint64_t dt_ns);
/* 拷表（§5.6）：锁内拷 entries + 两个总量 + ++dump_seq（序号一并带走，出锁后
 * 再读就是 data race）。调用方已 acquire 读到 ps；唯一约束是「不在信号
 * handler 里」—— 内部只在 ps->lock 里拷表，持锁并发调安全，与线程无关
 * （cfunc 分发、inspect 的服务线程都能调，§7-23）。拷贝失败（malloc）返回 0，
 * out 归零、仍可交给 prof_snapshot_free。 */
int prof_snapshot_take(struct ProfState *ps, ProfSnapshot *out, uint64_t *out_seq);
void prof_snapshot_free(ProfSnapshot *s); /* 释放深拷贝；重复调安全 */
/* 中途抓：把累计快照写成 <path>.{json,folded}，状态与采样不动（prof_finish
 * 是「终局 + 释放」，这个是「路过的出口」）。同 prof_snapshot_take：只要求
 * 「不在信号 handler 里」，与线程无关。返回 1 = 两个文件都写出（api.c 据此
 * 回 0/-1）。 */
int prof_dump_snapshot(VM *vm, const char *path);
void prof_arm_proc(Proc *p); /* run_proc 入口调：锚定首片起点，队等不算账 */
/* SIGUSR2 attach：给「启动时没 --profile / TA_PROF」的进程中途开采样。
 * arm = prof_init + 置门；dump_live 把快照写成 <dir>/prof-<n>.{json,folded}
 * 并报路径到 stderr，dir 由调用方给（TA_PROF_REQ），与 --profile 的
 * 文件基名 base 是两回事。这两个只准从 worker 正常上下文调（prof_dump_req
 * 消费点），handler 只置标志。
 * 「off」不在这一层：两个门（prof_on / alloc_prof_shift）由 inspect 的
 * prof.stop 直接 atomic_store 成 0（服务线程同步做，§5.6），prof_finish 只是
 * 终局清理（写终局报告 + 释放 ProfState；inspect 会话开的那份它只清表、不留痕）。 */
void prof_arm(VM *vm, const char *base);      /* base = prof_init 的输出文件基名 */
void prof_dump_live(VM *vm, const char *dir); /* dir = attach dump 的输出目录 */
uint64_t prof_now_ns(void);

/* ---- 分配归因（§5.8.1）：一张表两个权重，与 CPU 采样同一把锁 ----
 *
 * 采样 = 跳档：`b0 = before >> shift; b1 = after >> shift;`，跨过 b1-b0 个
 * 2^shift 字节的档就按当前调用栈记一个权重 `(b1-b0) << shift` 字节的样本。
 * 状态就是档位本身（没有 per-proc 计数器、没有随机数）。窗口内 heap_ptr
 * 只增、不进负向分支（GC 压回只发生在两次分配之间，§7-21）。 */
#define PROF_CPU 1   /* CPU 采样（时间权重，ns） */
#define PROF_ALLOC 2 /* 分配采样（字节权重） */

/* prof.start 的负载（§5.6）：构造者是服务线程（lib/inspect.c），认领者是
 * worker_loop —— 谁认领谁 free，结构体与其中的 dir 都由认领者释放（dir 由
 * 构造者 strdup）。base 不在这里：认领者按 "<dir>/prof-live" 拼（§5.5）。
 * dir **非空**（长度 ≥ 1）由投递方（lib/inspect.c 的 prof.start 参数校验）
 * 保证：认领者直接 strlen 它、拼 base，不再判 NULL/空串。 */
typedef struct {
    int kinds;       /* PROF_CPU | PROF_ALLOC */
    int alloc_shift; /* PROF_ALLOC 的档宽（2^shift 字节）；prof_arm_kinds 夹到 [12,24] */
    char *dir;       /* dump 输出目录，非空；认领者 free */
} InspectProfReq;

/* 跑 proc 的线程带着自己的 VM：proc_heap_alloc(Proc*, int) 没有 vm 参数，
 * 给 Proc 加回指是 +8 B/proc（1M ⇒ +8 MB，§2.3-3 挡掉）。run_proc 入口置
 * 一次，不恢复（同一 VM，§7-18）。非跑 proc 的线程读到 NULL ⇒ 不采样。 */
extern _Thread_local VM *ta_tls_vm;

/* 热路径开关：关着时就是一次 TLS 读 + 一次 relaxed load（§2.3-1）。必须写在
 * ta.h 里、`#include "ta_inline.h"` 之前 —— proc_heap_alloc 要用它。 */
static inline int ta_alloc_prof_on(void) {
    VM *vm = ta_tls_vm;
    return vm != NULL && atomic_load_explicit(&vm->alloc_prof_shift, memory_order_relaxed) != 0;
}

/* 跳档 → 走栈 → 累加（prof.c）。只在 arena bump 那一处被调（ta_inline.h 的
 * proc_heap_alloc 正常路径）。**取锁必须 trylock**：调用者可能持
 * procs_lock/mbox_lock，等 ps->lock 会把 procs_lock 挂住（§7-19）。 */
void alloc_prof_bump(Proc *p, int before, int after);
/* 分配权重的落点（prof.c）：与 prof_collect 同一张表、同一把 ps->lock，
 * trylock 抢不到就丢掉这次样本。栈由 vm_walk_stack 走。 */
void prof_collect_bytes(VM *vm, Proc *p, int64_t bytes);
/* 按 kinds 武装（§5.6）：vm->prof 为空时才 prof_init(vm, base)（只第一次 ——
 * prof.stop 之后再 prof.start 沿用第一份，不重 init、不重置 out_base）。
 * PROF_CPU ⇒ prof_on 门；PROF_ALLOC ⇒ alloc_prof_shift 门（档位夹到 [12,24]，
 * 四舍五入到 2 的幂是调用方的事）。返回 1 = 已武装，0 = 没状态（malloc 失败）。
 * 走这一条就是「inspect 会话开的状态」（prof_finish 只清表、不留痕）——
 * 另一个入口 prof_arm（SIGUSR2 / --profile）会把它标回去，见 prof.c。 */
int prof_arm_kinds(VM *vm, const char *base, int kinds, int alloc_shift);

/* inspect 的一轮 dump 出口（§5.6）—— **一个入口出 files + top**，因为 §5.5 的
 * prof.dump 要求两者同源：一次 prof_snapshot_take 的那一份快照既写文件又渲染
 * top（分母、样本集、轮次序号全同）。导出面上没有第二条 top 的路：写文件 +
 * top 的公开出口只有本函数；prof_snapshot_take 导出只为读总量/表项（prof.status
 * 与测试），它自己不写文件 —— 但它是公开的，谁都可以 take 一份读（这不破坏
 * 上面那句：破坏的是「同一轮里 files 与 top 同源」，而那只有本函数负责）。
 * 一行 stderr 都不打（D9：inspect 会话不留 "profiler:" 痕迹），打不开某个文件
 * 就少写那个，返回值体现。 */

/* 写出的文件位掩码（prof_dump_kinds 的返回值）：文件名里的 n 就是该轮的
 * dump_seq（n 只在 prof_snapshot_take 里 ++ 一次；一轮 dump 一个 n，两种图与
 * top 共用它 —— 一看就是同一轮，§5.5）。 */
#define PROF_OUT_CPU_JSON 1     /* <dir>/prof-<n>.json   */
#define PROF_OUT_CPU_FOLDED 2   /* <dir>/prof-<n>.folded */
#define PROF_OUT_ALLOC_JSON 4   /* <dir>/alloc-<n>.json  */
#define PROF_OUT_ALLOC_FOLDED 8 /* <dir>/alloc-<n>.folded */

/* top 列表的文本格式（prof_dump_kinds 的 top/top_cap/top_n 参数，§5.5 的
 * prof.dump.top），lib 只负责把它包成 JSON。每行一条、栈放最后：
 *
 *   <kind>\t<weight>\t<pct>\t<stack>\n
 *
 *   kind   "cpu" | "alloc"（kinds 里有的才出，cpu 块在前、alloc 在后）
 *   weight cpu = μs（weight_ns/1000，与同一轮 prof-<n>.json 的 weights 同口径）
 *          alloc = 字节（weight_bytes）
 *   pct    一位小数（0.0–100.0）；分母 = 同一份快照的 total_ns/1000（cpu）或
 *          total_bytes（alloc）；分母为 0 时写 0.0
 *   stack  函数名以 ';' 拼、**根→叶**（与 folded 同口径，未知名字回 fn#<id>）
 *
 * 每个 kind 各最多 top_n 条、按权重降序、权重为 0 的不列（与 prof_print_summary
 * 的 top-10 同一取舍）；装不下就停在最后一个完整行（不留半行）。 */

/* 一轮 dump：写 <dir>/prof-<n>.{json,folded}（CPU）与 <dir>/alloc-<n>.{json,folded}
 * （分配）——只写 kinds 里的那几张——并把 top 列表渲染进 top（cap 是它的字节
 * 预算，可为 0/NULL = 不要 top）。两者吃的是**同一份快照**：*out_seq 拿到的
 * 那个 n 所对应的 prof-<n>.json 的 "endValue"，就是 top 里 cpu 那几行的 pct
 * 分母（alloc 用 total_bytes，各算各的）。
 * 口径与 --profile 的终局 dump 一致：空表照写文件（与 prof_write_file 同立场）；
 * 写不出也照样占掉一个 seq（take 已经发生了）。top 用过的空串语义：out 在任何
 * 提前返回路径上都会被置成空串（cap>=1 时）。
 * 返回：>= 0 = 写出的文件位掩码（PROF_OUT_* 的或；0 = 一个都没写成）；
 *      -1 = 没得 dump（dir == NULL / top_cap < 0 / vm->prof == NULL / 拷表失败）。
 * out_seq 可为 NULL（不关心序号）；返回 -1 时 *out_seq 不动（不写）—— take
 * 之前就返回的两条自然不写，take 失败那条也不写（序号在 take 成功后才知道）。 */
int prof_dump_kinds(VM *vm, const char *dir, int kinds, int top_n, char *top, int top_cap,
                    uint64_t *out_seq);

/* ============================================================
 * trace sink (src/trace.c) — 默认关，TA 侧 trace.set_sink 显式打开
 *
 * 事件目录（ABI：事件名与参数语义是消费脚本的契约，只增不改）：
 *   SPAWN(parent, child)  SEND(from, to)  DIE(pid, reason_sym|-1)
 *   RUN(pid, dur_ns)      PARK(pid)       GC(pid, live_bytes, dur_ns)
 *
 * 全进程一条文件环，单写者线程落盘；每 worker 一条 SPSC 字节队列，
 * 全局字节预算满则丢弃并记数（写者补一条 drop-marker）。
 * hook 不持锁：TLS gate 关闭时是一次空判分支。
 * 二进制布局见 src/trace.c 头注释，解码见 tools/trace_decode.c。
 * ============================================================ */
void trace_init(VM *vm);
void trace_pool_alloc(VM *vm, int count);
void trace_bind(VM *vm, int idx);
void trace_free(VM *vm);
void trace_spawn(int parent, int child);
void trace_send(int from, int to);
void trace_die(int pid, int reason);
void trace_park(int pid);
int64_t trace_now(void);
void trace_run_end(int pid, int64_t t0);
void trace_gc(int pid, int live, int64_t t0);

/* trace 组位图（A/B 两个 bit；trace.c 的 selector 词表与内省共用这一份，
 * 不另造短名）。"all" 展开成两位都置。 */
enum { TRACE_GROUP_SCHED = 1, TRACE_GROUP_GC = 2, TRACE_GROUP_ALL = 3 };

/* 组名词表（trace.c 是唯一持有者）：1 = 认得（*mask 填位），0 = 不认得。
 * cfunc 那边把「不认得」当「业务事件名」放过去（C 层对业务词汇无知），而
 * 调试协议不能静默接受没生效的名字 ⇒ 内省侧靠这个函数把 trace.groups 的
 * 未知名挡成 -32602。 */
int trace_group_lookup(const char *name, unsigned *mask);

/* 下面的入口是既有 TA cfunc（trace.set_sink / enable / disable / set）的
 * 肉身：cfunc 要 Proc + 堆上的 HeapString，而内省服务线程两样都没有，
 * 所以薄入口只吃 C 字符串与位掩码（§5.2）。
 *
 * trace_sink_start 返回码：0 = 建好；-1 = 参数/环境不行；-2 = 已经有 sink
 * —— 一进程一次，协议层对「已有 sink」与「其它」的回包不同（-32000 与
 * -32602），所以两者必须分得开。 */
#define TRACE_SINK_OK 0
#define TRACE_SINK_ERR -1
#define TRACE_SINK_EXISTS -2
int trace_sink_start(VM *vm, const char *dir, int count, int64_t size);
/* 拨组：on!=0 → fetch_or，on==0 → fetch_and；没有 sink 返回 -1。
 * 位操作是原子的 ⇒ 任何线程可调，不需要投递到 worker（§5.6）。 */
int trace_groups_set(VM *vm, unsigned mask, int on);

#define TA_TRACE_DIR_MAX 256
/* 只读快照：sink_dir / 当前开着的组位图 / dropped / 当前文件字节。
 * 返回 1 = 有 sink（out 已填），0 = 没有 sink（out 不动）。
 * 读 vm->trace_sink 的安全性：它是启动后不变的指针，唯一写者就是调
 * trace.set 的那条线程（P0 里就是服务线程自己），而 sink 的寿命到
 * vm_free 的 trace_free —— 那时的服务线程已经由收场钩子 join 掉了
 * （§5.6 收场三条路径）。并发建两个 sink 的既有窗口见 §5.6 Tier 2。 */
typedef struct {
    char dir[TA_TRACE_DIR_MAX]; /* 超长目录名截断 */
    unsigned groups;
    uint64_t dropped;
    uint64_t bytes;
} TraceStatus;
int trace_status_get(VM *vm, TraceStatus *out);
void vm_register_trace_module(VM *vm); /* static host module "trace" */

/* debug */
void print_val(VM *vm, Val v);

/* ============================================================
 * C API — value constructors
 * ============================================================ */

/* val_int is static inline in ta_inline.h (the arithmetic opcodes build an
 * int result on every execution — it must not be an out-of-line call).
 * val_nil / val_true / val_false are static inline there too: every stage exit
 * and every "return nil" in both dispatchers used to pay a bl/ret for a
 * constant. */
Val val_float(double d);
Val val_symbol(uint32_t idx);
int vm_intern_symbol(VM *vm, const char *name);
/* 读符号名；下标越界返回 NULL。持 sym_lock 取 (symbols, sym_count) 的
 * 一致快照——读侧无锁会把「旧数组 + 新计数」拼在一起（越界读）。返回的
 * 字符串由 VM 拥有（strdup 后不再移动），解锁后指针仍有效。 */
const char *vm_symbol_name(VM *vm, uint32_t idx);

Val val_pid(uint32_t pid);

/* heap-allocated constructors (require process context) */
Val val_pair(Proc *p, Val car, Val cdr);
/* 分配 n slot 的 tuple，slot 内容未初始化（调用方在分配之后填：堆地址在
 * 下一次 proc_heap_alloc 之前不会变，但不能先算再分配）。 */
Val val_tuple_new(Proc *p, int n);
Val val_string(Proc *p, const char *data, int len);
Val val_bytes(Proc *p, const uint8_t *data, int len);

/* VM DOWN message (lib/down.ta): reserve down_msg_heap_bytes first, close the
 * GC gate, then down_msg_build — the reason may need a String allocation. */
int down_msg_heap_bytes(VM *vm, Val reason);
Val down_msg_build(VM *vm, Proc *p, Val ref, Val pid, Val reason);

/* ============================================================
 * C API — 资源值（src/resource.c，docs/c-resource-design.md）
 * ============================================================ */

/* 模块在 cfunc 里造资源值：payload malloc 一份，header 在当前 actor 的
 * 堆/chunk 里（ccall 窗口内造的走 chunk，回调收敛时 rebuild 进堆）。
 * 归属 = 当前 proc。dtor 约束见 docs/c-module.md §6.1：不分配 TA 值、
 * 不重入 VM、可以阻塞。OOM 与 val_pair 同款：直接 abort。 */
Val ta_resource_new(Proc *p, void *ptr, void (*dtor)(void *));
/* 标签检查版取 header：非资源值返回 NULL（模块操作开头一条 if 防错型） */
HeapResource *val_get_resource(Val v);
/* 显式释放（模块 close 的底层）：跑 dtor + free payload，header 的 res 置
 * NULL。幂等：res == NULL 即已释放，重复调用是 no-op。 */
void ta_resource_release(HeapResource *r);
/* 模块每个入口的唯一前置：解析句柄 → 校验归属 → 校验是否已释放。
 *   0   可用；header 从 *out 交回，payload 在 (*out)->res。
 *  -1   不是资源值（伪造/错型；typecheck 挡得住，仍廉价地拒）。
 *  -2   非本 actor 所有（副本已随投递移交，payload 属接收者）。
 * closed_code  句柄已释放（res == NULL）时的返值，只这一处因调用方语义而
 * 不同：操作入口传 -1（失效），close 传 1（对已释放的句柄幂等成功，模块
 * 契约见 lib/buffer.ta 等）。返回非 0 时不写 *out。
 * 归属先于释放检查：release 已经 free 掉 payload，投递出去的旧副本可以活
 * 得比它久，只有属主能读 r->res。 */
int ta_resource_open(Val v, Proc *self, HeapResource **out, int closed_code);

/* 树遍历三件套（pair/closure 递归下钻；堆内与 fragment 布局同构，通用）：
 * val_has_resource —— 树里是否含资源（快路径校验、peek 禁令、timer 拒绝）；
 * val_set_resource_owner —— 归属改写（投递移交的三处改写共用）；
 * resource_release_tree —— owner_pid == 给定 pid 的副本逐个 release
 *（proc_die / vm_free 的 fragment drain 用）。 */
int val_has_resource(Val root);
void val_set_resource_owner(Val root, int owner_pid);
void resource_release_tree(Val root, int owner_pid);

/* 投递前校验（mbox_deliver 快路径入口）：msg 树含资源时检查
 * sender 非空且每个副本 owner_pid == sender->pid、无重复 payload、
 * target != sender（self-send）。0 = 通过或无资源；-1 = 违规。
 * NULL-safe：sender 为 NULL（poller 线程）时含资源即违规。 */
int resource_send_check(Val msg, Proc *sender, Proc *target);

/* 线性扫一段 bump 堆 [space, space+bytes)，未转发且 owner_pid == pid 的
 * HEAP_RESOURCE 逐个 release（gc.c 的 fromspace 兜底、proc_die/vm_free
 * 的活堆兜底共用）。skip_forwarded=1 时跳过 FLAG_FORWARDED 副本。
 * 除资源外的堆对象只按 obj_size 步进，不读不碰。 */
void resource_release_space(uint8_t *space, int bytes, int pid, int skip_forwarded);

/* ============================================================
 * C API — value predicates & accessors
 * ============================================================ */

/* val_get_int / val_get_float / val_to_double / val_from_double are static
 * inline in ta_inline.h, alongside val_is_int / val_is_float (all of them sit
 * on the arithmetic/comparison hot paths — they must not be out-of-line
 * calls; as out-of-line calls each OP_ADD cost 3-4 real `bl`s).
 *
 * Contract of the float conversions — a float value is a normal
 * (non-NaN-boxed) double, i.e. a value whose top 16 bits fall outside the
 * tag range [TAG_FIRST, TAG_LAST]; see ta_inline.h / the ta.h tag table.
 * val_to_double widens int → double for mixed arithmetic; val_from_double
 * never narrows back to int (any op involving a float stays float). */

int val_is_nil(Val v);

/* val_is_true / val_get_car / val_get_cdr / val_is_pair are static inline in
 * ta_inline.h — they sit on the OP_JIF/OP_CAR/OP_CDR hot paths of both
 * dispatchers and must not be out-of-line calls. */
int val_is_symbol(Val v);
uint32_t val_get_symbol(Val v);

int val_is_pid(Val v);
uint32_t val_get_pid(Val v);

int val_is_pid(Val v);

int val_is_string(Val v);
HeapString *val_get_string(Val v);

int val_is_bytes(Val v);
HeapBytes *val_get_bytes(Val v);

/* Comparison/equality semantics used by the opcode dispatch (src/vm.c
 * LOP_EQ/LOP_LT/...) — helpers all live in src/vm.c since the vm.c/main.c
 * split, except cmp_numeric_path,
 * a static inline in ta_inline.h (fires on every comparison in both dispatch
 * loops; int/float tower, issue #92/#159). One implementation, no fork:
 *   val_equal — strings by content, immediates by value, heap by identity
 * (static inline in ta_inline.h for the same reason: it fires on every
 * OP_EQ/OP_NE and on the C backend's rt_eq.) */

/* ============================================================
 * Deep copy
 * ============================================================ */

/* 深拷贝到 target 堆。res_err 非 NULL（spawn 路径）时做资源收口校验：
 * 每个 HEAP_RESOURCE 必须 owner_pid == self->pid（self = 发起方，显式
 * 传入的父 proc）且 payload 不重复，
 * 检出违规置 *res_err = 1 并中止拷贝（返回值未定义，调用方负责
 * proc_die）；NULL（recv 路径）跳过校验——fragment 入队时已验过。 */
Val val_deep_copy(Proc *self, Proc *target, Val v, int *res_err);
/* Deep copy for callback convergence: chunk objects rebuild in the heap,
 * arena (heap) objects pass through untouched, immediates as-is. */
Val val_converge_copy(Proc *target, Val root);
/* 值树总字节数：min_object 是最小对象下限（GC 堆用 TA_HEAP_MIN_OBJECT，
 * 消息分片传 0 = 无下限），has_res 非 NULL 时顺带报「树里含资源」。 */
int val_tree_size(Val root, int min_object, int *has_res);

/* ============================================================
 * Utility — dynamic array growth macro
 * ============================================================ */
#define DA_GROW(ptr, count, cap)                                                                   \
    do {                                                                                           \
        if ((count) >= (cap)) {                                                                    \
            (cap) = (cap) ? (cap) * 2 : 16;                                                        \
            (ptr) = realloc((ptr), (cap) * sizeof(*(ptr)));                                        \
        }                                                                                          \
    } while (0)

/* ============================================================
 * Garbage collection
 *
 * Collectors run in place from proc_heap_alloc, gated by Proc.gc_gate: a
 * collection only happens while no code holds a live heap reference outside
 * the TA stack, so no value ever has to be rooted. The arena is a fixed
 * reservation that never moves (a collection swaps its two semispaces).
 * See docs/design-decisions.md D11.
 * ============================================================ */

int gc_collect(Proc *p, int extra_room);
/* 尺寸公式的唯一一份：单个堆对象的裸字节数（未对齐、无最小对象下限），按
 * HeapHeader->type 分发。三处用户各自套自己的对齐 ——
 *   gc / resource.c 空间扫描 / val_tree_size → gc_obj_size（下，GC 堆）
 *   消息分片布局（scheduler.c frag_copy）→ FRAG_ALIGN8（分片不是 GC 堆，
 *   没有最小对象下限）。
 * 未知 type 直接 abort：步进错一拍就等于把堆读成垃圾。 */
int gc_obj_raw_size(void *obj);
/* 单个堆对象的完整分配大小（含 ta_heap_object_size 对齐）：GC 内部与
 * resource.c 的线性空间扫描共用（步进必须与分配一致）。 */
int gc_obj_size(void *obj);
/* Convergence slow path: a collection that also promotes reachable chunk
 * objects (issue #160). Roots are the TA stack plus *extra_root (updated in
 * place). Returns 0; running out of cap is fatal here — a callback result
 * that cannot fit is a genuine out-of-memory. */
void gc_collect_converge(Proc *p, Val *extra_root);
/* OOM 现场：线性扫一遍 arena，把「这个 actor 手里攥着什么」数到 stderr ——
 * 按 HeapHeader->type 的字节/对象直方图 + 最大的几个对象。只读、不分配
 * （崩溃现场不能再次分配）。arena 里是完整对象还是半成品取决于调用点：
 * 只给「arena 静止且完整」的现场调（proc_oom_finish / ta_arena_fatal），
 * 见 docs/oom-isolation-design.md。 */
void gc_heap_report(Proc *p);
/* 同上，但同一份字节也追进 vm->oom_report 缓冲（'oom 隔离收场的写入点）。
 * 两条路子分开是因为 stderr 那份还有别的调用者（ta_inline.h 的
 * ta_arena_fatal，仓里改不了）：stderr 的字节必须逐字节不变，所以只能多
 * 一个入口，不能改 gc_heap_report 的签名。 */
void gc_heap_report_oom(VM *vm, Proc *p);

/* 'oom 报告缓冲（§5.8）：只留最近一份，最多 TA_OOM_REPORT_MAX 字节。
 * 写点是 proc_oom_finish（reset 一次 + 每段文本 append 一次），读点是
 * 内省模块。文本按整行存：容量不够时只收得下完整行，绝不截在半行里。 */
#define TA_OOM_REPORT_MAX 8192
void vm_oom_report_reset(VM *vm); /* 清空 + 记墙上钟（CLOCK_REALTIME） */
void vm_oom_report_append(VM *vm, const char *text, int len);
/* 返回写进 out 的字节数（≤ cap）；0 = 还没有过 'oom。ts_ms/truncated 写
 * 向两个出参（可为 NULL）。 */
int vm_oom_report_read(VM *vm, char *out, int cap, int64_t *ts_ms, int *truncated);

/* 上面那份报告里的 walker：**纯读、不分配、不持锁**（锁由调用者拿 —— 它是
 * VM 层快照函数的内部件，不直接给 C 模块用）。arena 里是完整对象还是半成品
 * 取决于调用点，所以遇到 type 越界 / off+sz 越过 heap_ptr 就 break 并置
 * *out_truncated（不能报错，也不能当作「堆已经乱了」，§7-14）。
 * 预算（max_objs / max_bytes，<=0 = 不限）任一到就停并置 truncated。
 * out：直方图（下标 = type - 1）；top：top_n 个最大的对象，由本函数清零，
 * 返回写进 top 的条数（0..top_n）。 */
int heap_walk_hist(const Proc *p, HeapBucket *out, int top_n, HeapTop *top, int max_objs,
                   int max_bytes, int *out_truncated);
/* 六个堆类型名（pair/clos/string/bytes/resource/tuple，未知 → "?"）。一个来源：
 * 崩溃报告与 by_type 的 type 字段都读它，不另造短名。 */
const char *heap_type_name(int type);

/* 一次「进不去的拷贝」的现场：拷贝要进 arena 却失败了，那棵树还在父堆 /
 * off-heap 分片里（arena 是空的，gc_heap_report 一无所获），而「是谁要的」
 * 决定该去翻哪一行代码。两半都可缺：说得出多少报多少。 */
typedef struct {
    const Val *tree;   /* 拷不进来的那棵树；NULL = 说不清是什么 */
    const VM *vm;      /* 走 asker 的栈帧用；asker 为 NULL 时不看 */
    const Proc *asker; /* 要这次拷贝的 actor（父 actor / sender） */
} OomCopy;
void gc_copy_report(OomCopy copy);

/* All static inline helpers (proc_push/pop/peek, proc_heap_alloc,
 * proc_arena_grow, val_as_pair/clos, etc.) live here: */
#include "ta_inline.h"

#endif /* TA_H */
