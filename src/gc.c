/*
 * gc.c — Semispace copying garbage collector for TinyActor
 */

#include "ta.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef GC_DEBUG
#include <assert.h>
#define GC_ASSERT(x) assert(x)
#else
#define GC_ASSERT(x) ((void)0)
#endif

/* gc_obj_raw_size — 只有一个裸指针时的入口（GC 搬运、resource.c 的空间
 * 扫描）：尺寸表唯一一份在 ta_inline.h 的 heap_obj_raw_size（内联版），
 * 值路径（拷贝 / 预估）直接用它，不必过一次真实调用。 */
int gc_obj_raw_size(void *obj) { return heap_obj_raw_size((HeapHeader *)obj); }

int gc_obj_size(void *obj) { return ta_heap_object_size(gc_obj_raw_size(obj)); }

static int in_fromspace(Proc *p, void *ptr) {
    return (uint8_t *)ptr >= p->mem && (uint8_t *)ptr < p->mem + p->heap_ptr;
}

/* Sources a collection copies from. Normally just fromspace; a convergence
 * collection (CallbackArena.promote) also copies reachable chunk objects —
 * they enter the same Cheney scan and forwarding discipline as fromspace
 * objects, which is what makes callback-exit promotion one mechanism
 * instead of a special one (issue #160). */
static int gc_copyable(Proc *p, void *ptr) {
    if (in_fromspace(p, ptr))
        return 1;
    return p->ccall != NULL && p->ccall->promote && val_in_chunk(p, ptr);
}

static int gc_collect_internal(Proc *p, int extra_room, Val *extra_root);

static void *gc_copy_obj(Proc *p, void *obj) {
    HeapHeader *h = (HeapHeader *)obj;
    GC_ASSERT(gc_copyable(p, obj));
    if (h->flags & FLAG_FORWARDED) {
        /* forwarding pointer stored after header */
        void *fwd;
        memcpy(&fwd, (uint8_t *)obj + sizeof(HeapHeader), sizeof(void *));
        return fwd;
    }
    int sz = gc_obj_size(obj);
    sz = (sz + 7) & ~7; /* align to 8 */
    /* The compacted live set has to land strictly below the destination's
     * stack area (the stack is copied in afterwards). gc_collect sized the
     * destination from an upper bound of the live set, so this is an
     * internal invariant — a violation means the bound was wrong, which is
     * a bug to fix, not a condition to handle. */
    if (p->gc_to_size + sz > p->gc_to_cap + p->sp * (int)sizeof(Val))
        ta_arena_fatal(p, "live set does not fit below the stack during collection", sz);
    void *new_obj = p->gc_to + p->gc_to_size;
    memcpy(new_obj, obj, sz);
    p->gc_to_size += sz;
    /* leave forwarding pointer */
    h->flags |= FLAG_FORWARDED;
    memcpy((uint8_t *)obj + sizeof(HeapHeader), &new_obj, sizeof(void *));
    GC_ASSERT((uint8_t *)new_obj >= p->gc_to && (uint8_t *)new_obj < p->gc_to + p->gc_to_size);
    return new_obj;
}

static void gc_copy_val(Proc *p, Val *v) {
    uint64_t tag = val_tag(*v);
    if (tag != TAG_PAIR && tag != TAG_CLOS && tag != TAG_STRING && tag != TAG_BYTES &&
        tag != TAG_RESOURCE && tag != TAG_TUPLE)
        return; /* immediate value, no heap pointer */
    void *ptr = (void *)(uintptr_t)(*v & 0x0000FFFFFFFFFFFFULL);
    if (!gc_copyable(p, ptr))
        return;
    void *new_ptr = gc_copy_obj(p, ptr);
    *v = (*v & 0xFFFF000000000000ULL) | (uint64_t)(uintptr_t)new_ptr;
}

static void gc_scan_tospace(Proc *p) {
    int scan = 0; /* the heap starts at the bottom of the block */
    while (scan < p->gc_to_size) {
        GC_ASSERT(scan <= p->gc_to_size);
        HeapHeader *h = (HeapHeader *)(p->gc_to + scan);
        GC_ASSERT(h->type == HEAP_PAIR || h->type == HEAP_CLOS || h->type == HEAP_STRING ||
                  h->type == HEAP_BYTES || h->type == HEAP_RESOURCE || h->type == HEAP_TUPLE);
        switch (h->type) {
        case HEAP_PAIR: {
            HeapPair *hp = (HeapPair *)h;
            gc_copy_val(p, &hp->car);
            gc_copy_val(p, &hp->cdr);
            break;
        }
        case HEAP_CLOS: {
            HeapClosure *hc = (HeapClosure *)h;
            for (int i = 0; i < hc->nfree; i++)
                gc_copy_val(p, &hc->free[i]);
            break;
        }
        case HEAP_TUPLE: {
            HeapTuple *ht = (HeapTuple *)h;
            for (int i = 0; i < ht->len; i++)
                gc_copy_val(p, &ht->slot[i]);
            break;
        }
            /* HEAP_STRING / HEAP_BYTES / HEAP_RESOURCE have no child Val refs
             * (HEAP_RESOURCE 只拷贝 header：owner_pid/res 指针随 memcpy 一起
             * 进 tospace，payload 在堆外不受影响) */
        }
        int sz = gc_obj_size(h);
        scan += (sz + 7) & ~7;
    }
}

/* Collect the live set into a fresh semispace, growing the arena when the
 * caller needs room beyond what compaction alone frees.
 *
 * extra_room: usable bytes the caller needs on top of the current live
 * set (proc_heap_alloc passes the incoming object's size; a pure
 * compaction passes 0). Returns 0 on success, -1 when even the
 * TA_ACTOR_HEAP cap cannot fit live + extra — the caller decides whether
 * that is fatal.
 *
 * Growth needs no rebase pass anywhere else: the collection already
 * copies every live object and fixes every TA-stack Val, so "grow" and
 * "compact" are the same operation at different destination sizes. */
int gc_collect(Proc *p, int extra_room) { return gc_collect_internal(p, extra_room, NULL); }

/* Convergence slow path (issue #160): promote the callback's result graph
 * by collecting with the chunk arena as a second source space. *extra_root
 * (the result Val, still in the caller's local) is rooted and updated in
 * place. Falling short of the cap is a genuine out-of-memory — the result
 * has nowhere to land. */
void gc_collect_converge(Proc *p, Val *extra_root) {
    p->ccall->promote = 1;
    int rc = gc_collect_internal(p, p->ccall->total, extra_root);
    p->ccall->promote = 0;
    if (rc != 0)
        /* 竭尽不收场：标记 'oom（幂等），失败发生在拷贝前的 sizing 阶段，
         * chunk 与结果 Val 原样未动 —— do_ccall 检查 oom_dying 后走 cfunc
         * die 收口（结果丢弃，callback_arena_release 已由调用方完成）。 */
        proc_oom_mark(p, "callback result does not fit: heap + stack exceed the arena",
                      p->ccall->total);
}

static int gc_collect_internal(Proc *p, int extra_room, Val *extra_root) {
    int64_t trace_t0 = trace_now();
    if (p->mem == NULL)
        return 0; /* idle proc with no heap — nothing to collect */
    GC_ASSERT(p->heap_ptr >= 0 && p->heap_ptr <= p->mem_size);

    /* Size the destination: an upper bound of the live set (heap_ptr),
     * the caller's extra room, and the stack — then doubling headroom so
     * growth is not immediately followed by another growth. */
    int cap = ta_arena_cap_env();
    int stack_bytes = -p->sp * (int)sizeof(Val);
    /* Sizing counts the deepest reserved frame floor (proc_stack_lo), not just
     * the live top: the heap-side fit invariant is heap_top <= floor, and
     * the collection is what restores it — sizing against the live top
     * alone would let the compacted heap land inside a frame whose pushes
     * come later (#248). stack_bytes stays sp-based: it doubles as the
     * memcpy length for the live stack region. */
    int stack_floor_bytes = -proc_stack_lo(p) * (int)sizeof(Val);
    int need = p->heap_ptr + extra_room + stack_floor_bytes;
    int want = p->mem_size;
    while (want < need && want < cap)
        want *= 2;
    if (want > cap)
        want = cap;
    if (want < need)
        return -1; /* does not fit even at the cap */

    /* Tospace is the previous fromspace, swapped after each collection;
     * grow the buffer when the arena outgrew it. */
    if (p->gc_to == NULL) {
        p->gc_to = calloc(1, want);
        if (p->gc_to == NULL)
            ta_arena_fatal(p, "cannot reserve the collection semispace", want);
        p->gc_to_cap = want;
    } else if (p->gc_to_cap < want) {
        uint8_t *grown = realloc(p->gc_to, want);
        if (grown == NULL)
            ta_arena_fatal(p, "cannot reserve the collection semispace", want);
        p->gc_to = grown;
        p->gc_to_cap = want;
    }
    p->gc_to_size = 0;

    /* Roots are the Proc's published interpreter state: the TA stack plus the
     * accumulator. A collection runs from proc_heap_alloc only while the GC
     * gate is open, which callers guarantee means every live heap reference
     * has been published into Proc first (PUB_REGS in vm.c) — the VM keeps its
     * hot copies in C locals, so the published fields are the roots.
     * extra_root covers a value still living only in a caller's local (the
     * ccall convergence result). */
    if (extra_root != NULL)
        gc_copy_val(p, extra_root);
    gc_copy_val(p, &p->acc);
    Val *stack = (Val *)(p->mem + p->mem_size);
    for (int i = p->sp; i < 0; i++) {
        gc_copy_val(p, &stack[i]);
    }

    /* Scan tospace (fix internal refs) */
    gc_scan_tospace(p);
    GC_ASSERT(p->gc_to_size <= p->gc_to_cap);

    /* Swap from/to. The old block becomes the next tospace (the buffers
     * ping-pong); it is grown on demand by the gc_to == NULL / realloc
     * paths at the top of this function, and released by proc_die /
     * vm_free alongside p->mem. */
    uint8_t *old_mem = p->mem;
    int old_size = p->mem_size;
    /* fromspace 兜底扫描的上界：swap（下一行）会把 p->heap_ptr 覆盖成
     * tospace 的 live 大小，旧值必须先存下来（docs/c-resource-design.md §6.2）。 */
    int old_heap_ptr = p->heap_ptr;
    proc_set_mem(p, p->gc_to, p->gc_to_cap); /* == want */
    p->heap_ptr = p->gc_to_size;
    p->gc_to = old_mem;
    p->gc_to_cap = old_size;
    p->gc_to_size = 0;

    /* Copy stack data to the high end of the (possibly larger) new block. */
    int old_off = old_size + p->sp * (int)sizeof(Val);
    int new_off = p->mem_size + p->sp * (int)sizeof(Val);
    if (stack_bytes > 0) {
        memcpy(p->mem + new_off, old_mem + old_off, (size_t)stack_bytes);
    }

    /* NOTE: the old fromspace is deliberately not cleared. Nothing reads
     * past the live region: gc_scan_tospace walks [0, gc_to_size) only, and
     * every slot the allocator hands out is zeroed by proc_heap_alloc, so
     * stale headers — including their FLAG_FORWARDED bits — are never
     * observed. memset'ing the buffer would commit every page of the arena
     * on each cycle for nothing. */
    /* fromspace 兜底释放（§6.2）：旧空间里未被转发的 HEAP_RESOURCE 是
     * 确认不可达的垃圾，owner_pid == 本进程的跑 dtor。被转发的副本已进
     * tospace，跳过——forwarding 指针踩踏过它的字段（含 res 低 2 字节），
     * 见 resource.c resource_release_space 注释。 */
    resource_release_space(old_mem, old_heap_ptr, p->pid, 1);

    /* When to collect next: once the heap has grown to twice the live set —
     * garbage stays under 50% of the arena. The floor keeps tiny actors
     * from collecting on every allocation. No ceiling: trigger is always
     * above the post-collection heap_ptr, so a stable live set (e.g. a
     * compiler's AST) never degrades into a collection per allocation;
     * room is found by the growth collections instead. */
    p->gc_trigger = 2 * p->heap_ptr;
    if (p->gc_trigger < 4096)
        p->gc_trigger = 4096;
    trace_gc(p->pid, p->heap_ptr, trace_t0);
    return 0;
}

/* ================================================================
 * OOM 现场报告 — 把 arena 里有什么数出来
 *
 * 为什么不是 Go 那种按分配点采样的 heap profile：arena 是每 actor 私有、
 * 有 cap 的连续块，每个对象自带 HeapHeader —— 「谁炸的」cap 已经指名 pid，
 * 「攥着什么」线性扫一遍 fromspace 就是全量答案（比采样准），不需要每对象
 * 一份分配点标签。真缺口是崩溃报告答不了这个。
 *
 * 只读、不分配（崩溃现场不能再分配）：栈上数组 + 一次格式化到栈缓冲。
 * 步进纪律同 resource_release_space / gc_scan_tospace（8 对齐，尺寸唯一
 * 来源 gc_obj_size）。任何一步看着不对就停 —— 诊断路径不能自己变成事故
 * （读越界，或死循环）。
 * ================================================================ */

#define HEAP_REPORT_TOP 5                    /* 单独列出来的最大对象个数 */
#define HEAP_REPORT_PREVIEW HEAP_PREVIEW_MAX /* 最大对象可读正文的前缀长度 */

const char *heap_type_name(int type) {
    switch (type) {
    case HEAP_PAIR:
        return "pair";
    case HEAP_CLOS:
        return "clos";
    case HEAP_STRING:
        return "string";
    case HEAP_BYTES:
        return "bytes";
    case HEAP_RESOURCE:
        return "resource";
    case HEAP_TUPLE:
        return "tuple";
    default:
        return "?";
    }
}

/* 字节数写法：小于 1 KiB 就老实报 B，别把 16 B 说成 "0 KiB"。 */
static void heap_size_str(char *out, int bytes) {
    if (bytes < 1024)
        snprintf(out, 16, "%d B", bytes);
    else
        snprintf(out, 16, "%d.%d KiB", bytes / 1024, (bytes % 1024) * 10 / 1024);
}

/* 正文预览：只留可打印 ASCII，其余压成 '.'（一行一条诊断，别被换行拆了）。 */
static void heap_preview(char *out, const char *data, int len) {
    int n = len < HEAP_REPORT_PREVIEW ? len : HEAP_REPORT_PREVIEW;
    for (int i = 0; i < n; i++) {
        unsigned char c = (unsigned char)data[i];
        out[i] = (c >= 0x20 && c < 0x7f) ? (char)c : '.';
    }
    out[n] = '\0';
}

/* 正文可读长度：clamp 到对象自己的尺寸。半截对象 / 没写完的 header 会让 len
 * 大于本体 —— 那正是「按 len 读就越界」的那一刀。有效堆上 sz - 头 ≥ len
 * （string 还多一个 NUL），所以对合法堆这是恒等变换。 */
static int heap_body_len(const HeapHeader *h, int sz) {
    int hdr, len;
    if (h->type == HEAP_STRING) {
        hdr = (int)sizeof(HeapString);
        len = ((const HeapString *)h)->len;
    } else {
        hdr = (int)sizeof(HeapBytes);
        len = ((const HeapBytes *)h)->len;
    }
    int room = sz - hdr;
    if (room < 0)
        room = 0;
    if (len < 0)
        len = 0;
    return len < room ? len : room;
}

/* 一个对象的正文前缀（只有 string / bytes 有正文，其它类型空串）。 */
static void heap_obj_preview(const HeapHeader *h, int sz, char *out) {
    out[0] = '\0';
    if (h->type == HEAP_STRING)
        heap_preview(out, ((const HeapString *)h)->data, heap_body_len(h, sz));
    else if (h->type == HEAP_BYTES)
        heap_preview(out, (const char *)((const HeapBytes *)h)->data, heap_body_len(h, sz));
}

int heap_walk_hist(const Proc *p, HeapBucket *out, int top_n, HeapTop *top, int max_objs,
                   int max_bytes, int *out_truncated) {
    int off = 0, total_objs = 0, total_bytes = 0;

    *out_truncated = 0;
    memset(out, 0, sizeof(HeapBucket) * HEAP_TUPLE);
    if (top_n > 0)
        memset(top, 0, sizeof(HeapTop) * (size_t)top_n);
    if (p->mem == NULL || p->heap_ptr <= 0)
        return 0;

    while (off < p->heap_ptr) {
        /* 步数预算（§5.8）：调用者可能正拿着别人的 mbox_lock，一眼堆的代价
         * 必须有上界。撞了预算就停，报的是「扫到的那一段」，不是错误。 */
        if ((max_objs > 0 && total_objs >= max_objs) ||
            (max_bytes > 0 && total_bytes >= max_bytes)) {
            *out_truncated = 1;
            break;
        }
        HeapHeader *h = (HeapHeader *)(p->mem + off);
        if (h->type < HEAP_PAIR || h->type > HEAP_TUPLE) {
            *out_truncated = 1;
            break; /* 不是完整对象（堆已乱）：停，报已数到的部分 */
        }
        int sz = gc_obj_size(h);
        if (sz <= 0 || off + sz > p->heap_ptr) {
            *out_truncated = 1;
            break;
        }
        int k = h->type - 1;
        out[k].bytes += sz;
        out[k].objs++;
        total_bytes += sz;
        total_objs++;
        if (top_n > 0 && sz > top[top_n - 1].size) { /* 插入 top-N（降序） */
            int i = top_n - 1;
            while (i > 0 && top[i - 1].size < sz) {
                top[i] = top[i - 1];
                i--;
            }
            top[i].size = sz;
            top[i].off = off;
            top[i].type = h->type;
            heap_obj_preview(h, sz, top[i].preview);
        }
        off += sz;
    }

    /* 有效条目是 top[] 的前缀（插入时始终从第 0 格往下填）。 */
    int n = 0;
    if (top_n > 0)
        while (n < top_n && top[n].size > 0)
            n++;
    return n;
}

/* 一行报告既到 stderr、又在 vm != NULL 时追进 'oom 报告缓冲（§5.8）。
 * 用 vsnprintf + fwrite 而不是 fprintf + 另一份副本：stderr 上的字节必须与
 * 改之前逐字节相同，一次格式化两处是最不容易走形的做法。行长上限远大于
 * 实际（最长那行是 largest + 44 B 预览 ≈ 80 B）。 */
static void heap_report_line(VM *vm, const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n <= 0)
        return;
    if (n >= (int)sizeof line)
        n = (int)sizeof line - 1;
    fwrite(line, 1, (size_t)n, stderr);
    if (vm)
        vm_oom_report_append(vm, line, n);
}

/* vm == NULL 就是原来的 gc_heap_report（只打 stderr）；非 NULL 时同一份字节
 * 也进 vm->oom_report（'oom 隔离收场的写入点）。 */
static void heap_report_emit(VM *vm, Proc *p) {
    HeapBucket hist[HEAP_TUPLE];
    HeapTop top[HEAP_REPORT_TOP];
    int truncated = 0;

    /* 空 arena 一行都不打（下面那行头是「有东西」的报告的头）。 */
    if (p->mem == NULL || p->heap_ptr <= 0)
        return;
    int ntop = heap_walk_hist(p, hist, HEAP_REPORT_TOP, top, 0, 0, &truncated);
    /* 脏堆（只数到一半）不加新行：这份 stderr 的字节是 crash/oom 套件在
     * 断言的东西，truncated 只用来说明「数到哪儿为止」，报告照旧打。 */
    (void)truncated;

    /* 直方图下标 = HeapHeader->type - 1（HEAP_PAIR..HEAP_TUPLE）；拷一份是因为
     * 下面按类型打印时会就地抹掉已报的桶。 */
    int bytes[HEAP_TUPLE], objs[HEAP_TUPLE];
    int total_bytes = 0, total_objs = 0;
    for (int i = 0; i < HEAP_TUPLE; i++) {
        bytes[i] = hist[i].bytes;
        objs[i] = hist[i].objs;
        total_bytes += bytes[i];
        total_objs += objs[i];
    }

    char size[16];
    heap_size_str(size, total_bytes);
    heap_report_line(vm, "tavm:   arena walk: %s in %d objects (heap since the last GC):\n", size,
                     total_objs);
    /* 按字节降序，每种类型一行（选择排序足够，6 种） */
    for (int row = 0; row < HEAP_TUPLE; row++) {
        int pick = -1;
        for (int i = 0; i < HEAP_TUPLE; i++)
            if (bytes[i] > 0 && (pick < 0 || bytes[i] > bytes[pick]))
                pick = i;
        if (pick < 0)
            break;
        heap_size_str(size, bytes[pick]);
        heap_report_line(vm, "tavm:     %-8s %10s %8d objs  avg %d B\n", heap_type_name(pick + 1),
                         size, objs[pick], bytes[pick] / objs[pick]);
        bytes[pick] = 0; /* 已报，抹掉让下一轮选下一个 */
    }
    /* 最大的几个对象：尺寸 + 类型 + 正文开头 —— 「a big string」与「那 24KB
     * 的工具输出 JSON」之间的差别就是这一行的全部价值。 */
    for (int i = 0, prev_sz = -1; i < ntop; i++) {
        if (top[i].size == prev_sz)
            continue; /* 同尺寸重复：一条就够（2722 个 24 B 的 pair 不是 5 条信息） */
        prev_sz = top[i].size;
        heap_report_line(vm, "tavm:     largest: %-8s %7d B%s%s%s\n", heap_type_name(top[i].type),
                         top[i].size, top[i].preview[0] ? " \"" : "", top[i].preview,
                         top[i].preview[0] ? "\"" : "");
    }
    fflush(stderr);
}

void gc_heap_report(Proc *p) { heap_report_emit(NULL, p); }

void gc_heap_report_oom(VM *vm, Proc *p) { heap_report_emit(vm, p); }

/* 「一次进不去的大拷贝」现场：死者是空 arena 的 actor，gc_heap_report 走
 * 不出任何东西，而那棵树还在父堆 / off-heap 分片里（拷贝成功才进 arena）。
 * 就地量一遍它：总量 + 对象数 + 类型分布 + 最大的那个字符串/bytes + 正文
 * 前缀 —— 「一坨 40 MiB 的 payload」和「第 2000 个 24 B 的 pair」是两种
 * 病，`need` 那个数字独自分不出来。尺寸公式同一个（val_node_shape）。 */
#define COPY_REPORT_TAGS 7 /* pair/clos/string/bytes/resource/tuple/imm */

static int copy_tag_slot(Val v) {
    switch (val_tag(v)) {
    case TAG_PAIR:
        return 0;
    case TAG_CLOS:
        return 1;
    case TAG_STRING:
        return 2;
    case TAG_BYTES:
        return 3;
    case TAG_RESOURCE:
        return 4;
    case TAG_TUPLE:
        return 5;
    default:
        return COPY_REPORT_TAGS - 1; /* 立即数（int/float/nil/symbol/fnid…） */
    }
}

/* 对象地址 → 去重排序的键。DAG 共享 / 同一个值被 N 个闭包各抓一份，在
 * 预估里就计成 N 份（val_deep_copy 是树拷，不保共享）—— 「一坨 39 MiB
 * 的 payload」和「一份 4 MiB 的 deps 被 10 个闭包各抓一份」修法完全相反，
 * 总量那个数分不出它们，去重后的节点数才行。 */
typedef struct {
    uintptr_t key;
    int sz;
} CopyNode;

static int copy_node_cmp(const void *a, const void *b) {
    uintptr_t x = ((const CopyNode *)a)->key, y = ((const CopyNode *)b)->key;
    return x < y ? -1 : x > y;
}

static void copy_message_report(Val root) {
    static const char *const names[COPY_REPORT_TAGS] = {"pair", "clos",  "string", "bytes",
                                                        "res",  "tuple", "imm"};
    Val *work = NULL;
    CopyNode *nodes = NULL;
    int n = 0, cap = 0, total = 0, objs = 0, best_sz = 0;
    int node_count = 0, node_cap = 0;
    int counts[COPY_REPORT_TAGS] = {0};
    Val best = 0;

    TA_PUSH(work, n, cap, root);
    while (n > 0) {
        Val v = work[--n];
        int nk = 0, raw = 0;
        const Val *kids = val_node_shape(NULL, v, &nk, &raw);
        counts[copy_tag_slot(v)]++;
        if (val_is_heap(v)) { /* 与 val_tree_size 同一套账：立即数不占拷贝的地 */
            int sz = (raw + 7) & ~7;
            sz = sz < TA_HEAP_MIN_OBJECT ? TA_HEAP_MIN_OBJECT : sz;
            total += sz;
            objs++;
            TA_PUSH(nodes, node_count, node_cap, ((CopyNode){(uintptr_t)val_heap_ptr(v), sz}));
            if (raw > best_sz && (val_tag(v) == TAG_STRING || val_tag(v) == TAG_BYTES)) {
                best_sz = raw;
                best = v;
            }
        }
        for (int i = nk - 1; i >= 0; i--)
            TA_PUSH(work, n, cap, kids[i]);
    }
    free(work);

    char size[16];
    heap_size_str(size, total);
    fprintf(stderr, "tavm:   copy tree: %s in %d objects (", size, objs);
    for (int row = 0, first = 1; row < COPY_REPORT_TAGS - 1; row++) {
        int pick = -1;
        for (int i = 0; i < COPY_REPORT_TAGS - 1; i++)
            if (counts[i] > 0 && (pick < 0 || counts[i] > counts[pick]))
                pick = i;
        if (pick < 0)
            break;
        fprintf(stderr, "%s%s %d", first ? "" : ", ", names[pick], counts[pick]);
        first = 0;
        counts[pick] = 0; /* 已报，抹掉让下一轮选下一个 */
    }
    fprintf(stderr, "), %d immediates\n", counts[COPY_REPORT_TAGS - 1]);

    qsort(nodes, (size_t)node_count, sizeof *nodes, copy_node_cmp);
    int distinct = 0, distinct_bytes = 0;
    for (int i = 0; i < node_count; i++) {
        if (i > 0 && nodes[i].key == nodes[i - 1].key)
            continue; /* 同一个对象又数了一次 */
        distinct++;
        distinct_bytes += nodes[i].sz;
    }
    free(nodes);
    if (distinct < node_count) {
        heap_size_str(size, distinct_bytes);
        fprintf(stderr, "tavm:   copy tree dedup: %s in %d objects (x%.1f repeat)\n", size,
                distinct, (double)node_count / (double)(distinct ? distinct : 1));
    }

    if (best_sz > 0) {
        const HeapHeader *h = val_heap_ptr(best);
        char preview[HEAP_REPORT_PREVIEW + 1];
        heap_preview(preview,
                     h->type == HEAP_STRING ? ((const HeapString *)h)->data
                                            : (const char *)((const HeapBytes *)h)->data,
                     h->type == HEAP_STRING ? ((const HeapString *)h)->len
                                            : ((const HeapBytes *)h)->len);
        fprintf(stderr, "tavm:   largest: %-8s %7d B \"%s\"\n", heap_type_name(h->type), best_sz,
                preview);
    }
    fflush(stderr);
}

/* 谁要的这次拷贝：要方（父 actor / sender）的 TA 栈帧，格式与 CRASH 报告
 * 同一份（leaf..root）。没有这一行，报告只说「有人往新 actor 塞了 39 MiB」，
 * 说不出是哪一行 spawn/send —— ai6 实测就卡在这里。 */
static void copy_asker_report(const VM *vm, const Proc *asker) {
    int frames[32];
    int depth = vm_walk_stack(vm, asker, frames, 32);

    fprintf(stderr, "tavm:   copy asked by pid %d", asker->pid);
    for (int i = 0; i < depth; i++) {
        const char *name = vm_fn_name(vm, frames[i]);
        fprintf(stderr, "%s%s (fn %d)", i == 0 ? " at " : " <- ", name ? name : "?", frames[i]);
    }
    fprintf(stderr, "\n");
    fflush(stderr);
}

/* TA_COPY_SKETCH=1：把拷贝树逐层剖开，每个孩子多大、是什么。总量/去重/最大
 * 字符串那三行能说出「一份 4.4 MiB 的 record 被复制了」，说不出 record 里
 * 哪个字段重 —— ai6 的答案是 CtlOps / types.Deps 这种「ops 记录里又抓了整
 * 份 deps」的递归，只有一层层的字节数看得出来。默认关：报告要短，剖开是
 * 一时之需。 */
static void sketch_children(const VM *vm, Val v, int depth, int *budget) {
    int nk = 0;
    const Val *kids = val_node_shape(NULL, v, &nk, NULL);
    for (int i = 0; kids != NULL && i < nk && *budget > 0; i++) {
        (*budget)--;
        Val c = kids[i];
        int sz = val_tree_size(c, TA_HEAP_MIN_OBJECT, NULL);
        char size[16], lab[96] = "";
        heap_size_str(size, sz);
        int cnk = 0;
        const Val *ck = val_node_shape(NULL, c, &cnk, NULL);
        if (ck != NULL && cnk > 0 && val_is_symbol(ck[0])) { /* 记录头 = 类型名 */
            const char *nm = vm_symbol_name((VM *)vm, val_get_symbol(ck[0])); /* 只读 */
            snprintf(lab, sizeof lab, "%s", nm ? nm : "?");
        } else if (val_is_string(c)) {
            HeapString *s = val_get_string(c);
            snprintf(lab, sizeof lab, "%.40s (%d B)", s->data, s->len);
        } else if (val_tag(c) == TAG_CLOS || val_tag(c) == TAG_CLOS_ID) {
            const char *nm = vm_fn_name(vm, (int)val_closure_entry(c));
            snprintf(lab, sizeof lab, "fn %ld %s", val_closure_entry(c), nm ? nm : "?");
        } else if (val_is_int(c)) {
            snprintf(lab, sizeof lab, "%lld", (long long)val_get_int(c));
        }
        fprintf(stderr, "tavm:   %*s[%d] %9s  %s\n", depth * 2, "", i, size, lab);
        if (depth < 5 && ck != NULL && sz > (1 << 13))
            sketch_children(vm, c, depth + 1, budget);
    }
}

/* 「进不去的拷贝」的全部现场，两半各报各的（缺哪半就少哪行，不编）。 */
void gc_copy_report(OomCopy copy) {
    if (copy.tree != NULL)
        copy_message_report(*copy.tree);
    if (copy.asker != NULL)
        copy_asker_report(copy.vm, copy.asker);
    if (copy.tree != NULL && copy.vm != NULL && getenv("TA_COPY_SKETCH") != NULL) {
        int budget = 90;
        fprintf(stderr, "tavm:   sketch (TA_COPY_SKETCH=1; 90 行内，只展开 >8 KiB 的孩子):\n");
        sketch_children((const VM *)copy.vm, *copy.tree, 1, &budget);
        fflush(stderr);
    }
}
