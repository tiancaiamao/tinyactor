/*
 * prof.c — sampling profiler for TinyActor (--profile flag).
 *
 * Linux requires _POSIX_C_SOURCE for clock_gettime/CLOCK_MONOTONIC/strdup
 * under -std=c99; macOS exposes them by default, which is why the build
 * only breaks on Linux. Must come before any #include.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

/*
 * Design: deterministic reduction-boundary sampling, not a signal/profiling
 * timer. The run loop records the wall-clock time (CLOCK_MONOTONIC) of
 * each 1000-instruction block (the reduction budget, aligned with
 * scheduler.c's MAX_REDUCTIONS) and attributes that whole block's
 * duration to the TA call stack observed at the block's end boundary.
 *
 * Why this beats SIGPROF/SETITIMER:
 *   - Race-free: the sample is taken on the run thread itself, inside the
 *     host run loop at an instruction boundary, when the Proc is fully
 *     consistent (mem stable — no realloc in flight). No cross-thread reads of
 *     proc memory, so proc_die's free(p->mem) can't be raced.
 *   - C calls are captured: a long str/file/net builtin call shows up as time
 *     attributed to the TA function that made the call (the boundary after
 *     the C call lands in the caller's frame). SIGPROF would show it as a
 *     mystery C-frame instead.
 *   - Portable and deterministic (no async-signal-safety concerns).
 *
 * Dump paths (prof_finish at run end, prof_dump_snapshot for live dumps):
 *   <base>.json    — Speedscope format: open in https://www.speedscope.app
 *   <base>.folded  — Brendan Gregg folded stacks: flamegraph.pl compatible
 *   stderr summary — total time, samples, top-10 hot functions
 * inspect 的一轮 dump（inspect-design §5.6）走 prof_dump_kinds，一轮里：
 *   <dir>/prof-<n>.{json,folded}   — CPU（μs，unit "microseconds"）
 *   <dir>/alloc-<n>.{json,folded}  — 分配（字节，unit "none"）
 *   + 同一份快照渲染出的 top 列表（返回给调用方，不落盘）
 * 两种图共用一套渲染器（差别只有取哪一列权重/单位/分母），共用同一个 n
 * （n 只在拷表里 ++ 一次），且一行 stderr 都不打（D9：inspect 会话不留
 * "profiler:" 痕迹）。
 *
 * 锁：ps->lock 只护表，且只在拷表（prof_snapshot_take）与累加时持有 ——
 * 写盘、排序、prof_fn_name 全在锁外（那些可能很慢；锁内进 prof_collect 的
 * 路径可能持着 p->mbox_lock，§5.6）。
 *
 * prof_on / prof are atomics: SIGUSR2 attach publishes them mid-run from one
 * worker while others sample at budget boundaries. Flag loads are relaxed (a
 * sample just before/after the flip is fine); the pointer is published release
 * and read acquire, so no worker sees a half-built ProfState. When off, the
 * hot loop pays ~zero.
 */

#include "lib/json_core.h"
#include "ta.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PROF_MAX_DEPTH 64 /* call-stack frames captured per sample */
#define PROF_HT_INIT_CAP 1024
#define PROF_ENTRY_INIT_CAP 64

/* ProfEntry（一条表项，frames[0] = 叶帧）与 ProfSnapshot 的定义在 ta.h ——
 * 模块可见（ABI 12），这里只用。 */

typedef struct {
    uint64_t hash;
    int entry; /* index into ProfState.entries; -1 = empty */
} ProfSlot;

typedef struct ProfState {
    pthread_mutex_t lock; /* protects entries/slots (multi-worker) */
    ProfEntry *entries;
    int entry_count, entry_cap;
    ProfSlot *slots;
    int slot_cap, slot_used;
    char *out_base; /* output file base: "<base>.json", "<base>.folded" */
    uint64_t total_ns;
    uint64_t total_samples;
    /* 分配权重的两个总量（§5.8.1）：写者只有 prof_collect_bytes，同样只在
     * 这把锁下写。total_bytes 是 alloc 侧 pct 的分母（§5.6）。 */
    uint64_t total_bytes;
    uint64_t total_alloc_samples;
    uint64_t wall_start_ns; /* prof_init timestamp — for coverage context */
    int dump_seq;           /* attach 会话内 dump 计数：prof-<n> 文件名去重 */
    /* 这份状态是 inspect 会话开的（§5.6）：prof_finish 见到它就只清表释放 ——
     * 不写文件、不打 stderr 摘要。否则一次纯 inspect 会话退出时会多几行
     * "profiler: …" 并落一份 prof-live.*（D9 不成立）。
     * 写者：prof_arm_kinds（武装即置 1）与 prof_arm（SIGUSR2 / --profile 那条
     * 薄封装，把它标回 0）；读者：prof_finish（终局线程）。原子：两者可能不在
     * 同一条线程上。 */
    atomic_int inspect_armed;
} ProfState;

/* 本线程正在跑 proc 的 VM（§7-18）：run_proc 入口置一次，不恢复（同一 VM）。
 * 非跑 proc 的线程（服务线程、poller、主线程直接调 API）读到 NULL ⇒ 不采样。 */
_Thread_local VM *ta_tls_vm;

/* ------------------------------------------------------------------ */
/* time                                                               */
/* ------------------------------------------------------------------ */

uint64_t prof_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* ------------------------------------------------------------------ */
/* stack walking                                                      */
/* ------------------------------------------------------------------ */

/* Stack walking lives in vm.c (vm_walk_stack + vm_fn_name) so the crash
 * report in scheduler.c can share it without --profile. 本文件只有两个
 * 采样入口走栈（prof_collect / prof_collect_bytes），输出侧只用
 * vm_fn_name 把 fid 解成名字。 */

/* ------------------------------------------------------------------ */
/* hash map: frames[] -> ProfEntry                                    */
/* ------------------------------------------------------------------ */

static uint64_t prof_hash_frames(const int *frames, int depth) {
    uint64_t h = 1469598103934665603ULL; /* FNV-1a offset basis */
    for (int i = 0; i < depth; i++) {
        h ^= (uint32_t)frames[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static void prof_rehash(ProfState *ps) {
    int newcap = ps->slot_cap * 2;
    ProfSlot *ns = calloc((size_t)newcap, sizeof(ProfSlot));
    if (!ns)
        return; /* keep old table; still correct, just slower */
    for (int i = 0; i < newcap; i++)
        ns[i].entry = -1;
    for (int i = 0; i < ps->slot_cap; i++) {
        if (ps->slots[i].entry < 0)
            continue;
        ProfEntry *e = &ps->entries[ps->slots[i].entry];
        uint64_t h = prof_hash_frames(e->frames, e->depth);
        int j = (int)(h & (newcap - 1));
        while (ns[j].entry >= 0)
            j = (j + 1) & (newcap - 1);
        ns[j] = ps->slots[i];
    }
    free(ps->slots);
    ps->slots = ns;
    ps->slot_cap = newcap;
}

static ProfEntry *prof_find_or_add(ProfState *ps, const int *frames, int depth, uint64_t hash) {
    if (ps->slot_cap == 0) {
        ps->slot_cap = PROF_HT_INIT_CAP;
        ps->slots = malloc((size_t)ps->slot_cap * sizeof(ProfSlot));
        if (!ps->slots) {
            ps->slot_cap = 0;
            return NULL;
        }
        for (int i = 0; i < ps->slot_cap; i++)
            ps->slots[i].entry = -1;
    }
    if ((ps->slot_used + 1) * 10 >= ps->slot_cap * 7)
        prof_rehash(ps);

    int mask = ps->slot_cap - 1;
    int j = (int)(hash & mask);
    while (ps->slots[j].entry >= 0) {
        ProfEntry *e = &ps->entries[ps->slots[j].entry];
        if (e->depth == depth && memcmp(e->frames, frames, (size_t)depth * sizeof(int)) == 0)
            return e;
        j = (j + 1) & mask;
    }
    /* new entry */
    if (ps->entry_count == ps->entry_cap) {
        int newcap = ps->entry_cap ? ps->entry_cap * 2 : PROF_ENTRY_INIT_CAP;
        ProfEntry *ne = realloc(ps->entries, (size_t)newcap * sizeof(ProfEntry));
        if (!ne)
            return NULL;
        ps->entries = ne;
        ps->entry_cap = newcap;
    }
    ProfEntry *e = &ps->entries[ps->entry_count];
    e->frames = malloc((size_t)depth * sizeof(int));
    if (!e->frames)
        return NULL;
    memcpy(e->frames, frames, (size_t)depth * sizeof(int));
    e->depth = depth;
    e->weight_ns = 0;
    e->samples = 0;
    e->weight_bytes = 0;
    e->samples_alloc = 0;
    ps->slots[j].hash = hash;
    ps->slots[j].entry = ps->entry_count++;
    ps->slot_used++;
    return e;
}

/* ------------------------------------------------------------------ */
/* public API                                                         */
/* ------------------------------------------------------------------ */

void prof_init(VM *vm, const char *out_path) {
    if (atomic_load_explicit(&vm->prof, memory_order_acquire))
        return;
    ProfState *ps = calloc(1, sizeof(ProfState));
    if (!ps)
        return;
    pthread_mutex_init(&ps->lock, NULL);
    ps->out_base = strdup(out_path ? out_path : "profile");
    if (!ps->out_base) {
        pthread_mutex_destroy(&ps->lock);
        free(ps);
        return;
    }
    ps->wall_start_ns = prof_now_ns();
    /* 两个 worker 先后收到 USR2 时可能同时进 arm：CAS 只让一份状态发布，
     * 输家销毁自己那份未发布的副本。 */
    struct ProfState *expected = NULL;
    if (!atomic_compare_exchange_strong_explicit(&vm->prof, &expected, ps, memory_order_release,
                                                 memory_order_acquire)) {
        free(ps->out_base);
        pthread_mutex_destroy(&ps->lock);
        free(ps);
        return;
    }
    atomic_store_explicit(&vm->prof_on, 1, memory_order_relaxed);
}

/* Reset p->prof_last before run_proc's first slice: run_proc anchors each
 * entry's slice time at its own start (below), so a proc's FIRST slice after
 * spawn/queue would otherwise charge its queue-wait time to a stale timestamp
 * (usually 0 → one gigantic bogus sample). Called when the proc leaves the
 * runq: only a worker's run_proc runs it next, so no fence needed. */
void prof_arm_proc(Proc *p) { p->prof_last = prof_now_ns(); }

void prof_collect(VM *vm, Proc *p, uint64_t dt_ns) {
    ProfState *ps = atomic_load_explicit(&vm->prof, memory_order_acquire);
    if (!ps || dt_ns == 0 || p->mem == NULL)
        return;

    int frames[PROF_MAX_DEPTH];
    int depth = vm_walk_stack(vm, p, frames, PROF_MAX_DEPTH);
    if (depth <= 0)
        return;
    uint64_t h = prof_hash_frames(frames, depth);

    pthread_mutex_lock(&ps->lock);
    ProfEntry *e = prof_find_or_add(ps, frames, depth, h);
    if (e) {
        e->weight_ns += dt_ns;
        e->samples++;
        ps->total_ns += dt_ns;
        ps->total_samples++;
    }
    pthread_mutex_unlock(&ps->lock);
}

/* 分配权重的落点（§5.8.1）：把 bytes 记到 p 当前那条栈上。与 prof_collect
 * 写同一张表、同一把 ps->lock，但**只能 trylock**：调用者可能是持
 * procs_lock 的 proc_die（DOWN 值的构造会分配，§7-19）⇒ 这条新锁序边
 * procs_lock → ps->lock 永远不能被「等」。抢不到就整个丢掉这次样本 —— 分配
 * 采样是档位级估计，丢一档不算错。
 *
 * depth <= 0（未建帧的 proc、spawn 时父线程往子 arena 的深拷）⇒ 丢弃不记账
 * （照上面 prof_collect 的早退）：否则火焰图里会凭空多一个空栈档位。
 *
 * 唯一一份累加核心：alloc_prof_bump（跳档算字节）与直接的字节入口都走这里。 */
void prof_collect_bytes(VM *vm, Proc *p, int64_t bytes) {
    ProfState *ps = atomic_load_explicit(&vm->prof, memory_order_acquire);
    if (!ps || bytes <= 0 || p->mem == NULL)
        return;
    int frames[PROF_MAX_DEPTH];
    int depth = vm_walk_stack(vm, p, frames, PROF_MAX_DEPTH);
    if (depth <= 0)
        return;
    uint64_t h = prof_hash_frames(frames, depth);
    if (pthread_mutex_trylock(&ps->lock) != 0)
        return; /* 表被占（拷表 / 别的采样线程）⇒ 丢这次样本 */
    ProfEntry *e = prof_find_or_add(ps, frames, depth, h);
    if (e) {
        e->weight_bytes += (uint64_t)bytes;
        e->samples_alloc++;
        ps->total_bytes += (uint64_t)bytes;
        ps->total_alloc_samples++;
    }
    pthread_mutex_unlock(&ps->lock);
}

/* 跳档（§5.8.1）：一次 arena bump 跨过了几个 2^shift 字节的档，就记一个权重
 * `(b1-b0) << shift` 字节的样本。**全仓唯一一处钩子**（ta_inline.h 的
 * proc_heap_alloc 正常 bump），大对象跳多档也只走一次栈（§7-20）—— 所以
 * b1-b0 用 int64 算；没跨档是最常见的情形，早退在走栈之前。
 * 走栈 / depth <= 0 丢弃 / trylock / 累加都在 prof_collect_bytes 里。 */
void alloc_prof_bump(Proc *p, int before, int after) {
    VM *vm = ta_tls_vm;
    if (vm == NULL)
        return; /* 不在跑 proc 的线程（§7-18） */
    int shift = atomic_load_explicit(&vm->alloc_prof_shift, memory_order_relaxed);
    if (shift <= 0)
        return; /* 关着（改档瞬间的陈旧读，至多漏/多记一档，§7-22） */
    int64_t b0 = (int64_t)before >> shift;
    int64_t b1 = (int64_t)after >> shift;
    if (b1 <= b0)
        return; /* 没跨档 */
    prof_collect_bytes(vm, p, (b1 - b0) << shift);
}

/* ------------------------------------------------------------------ */
/* output dump                                                        */
/* ------------------------------------------------------------------ */

static const char *prof_fn_name(const VM *vm, int fid) { return vm_fn_name(vm, fid); }

/* Intern a frame name into the speedscope frames table; returns its index. */
static int prof_intern_frame(const VM *vm, const char ***names, int *n, int *cap, int fid) {
    const char *name = prof_fn_name(vm, fid);
    char fallback[32];
    if (!name) {
        snprintf(fallback, sizeof(fallback), "fn#%d", fid);
        name = fallback;
    }
    for (int i = 0; i < *n; i++) {
        if (strcmp((*names)[i], name) == 0)
            return i;
    }
    if (*n == *cap) {
        int newcap = *cap ? *cap * 2 : 64;
        const char **nn = realloc((void *)*names, (size_t)newcap * sizeof(char *));
        if (!nn)
            return *n > 0 ? *n - 1 : 0;
        *names = nn;
        *cap = newcap;
    }
    (*names)[*n] = strdup(name);
    return (*n)++;
}

/* 两个权重各排各的：CPU 按 weight_ns、分配按 weight_bytes，都降序。用哪一个
 * 由 ProfUnit 定（prof_sort_snapshot）。 */
static int cmp_entry_ns_desc(const void *a, const void *b) {
    const ProfEntry *ea = a, *eb = b;
    if (ea->weight_ns < eb->weight_ns)
        return 1;
    if (ea->weight_ns > eb->weight_ns)
        return -1;
    return 0;
}

static int cmp_entry_bytes_desc(const void *a, const void *b) {
    const ProfEntry *ea = a, *eb = b;
    if (ea->weight_bytes < eb->weight_bytes)
        return 1;
    if (ea->weight_bytes > eb->weight_bytes)
        return -1;
    return 0;
}

/* 一份输出口径（§5.8.1「一个渲染器」）：CPU 与分配共用同一套渲染代码，差别
 * 只有「取哪一列权重 / 单位叫什么 / 分母用哪个总量」这三样。 */
typedef struct {
    int alloc;        /* 0 = 取 weight_ns（/1000 → μs）；1 = 取 weight_bytes */
    const char *unit; /* speedscope 的 "unit"：CPU 写 "microseconds"；分配必须写
                       * "none" —— 字节不是时间，写 "bytes" 会让 speedscope 拿
                       * 采样时长当分母去算占比（§5.8.1）。 */
} ProfUnit;

static const ProfUnit PROF_UNIT_CPU = {0, "microseconds"};
static const ProfUnit PROF_UNIT_ALLOC = {1, "none"};

/* 一条表项在当前口径下的权重（单位与 unit 一致：μs / 字节）。 */
static uint64_t prof_unit_weight(const ProfUnit *u, const ProfEntry *e) {
    return u->alloc ? e->weight_bytes : e->weight_ns / 1000;
}

/* 当前口径的总量：speedscope 的 endValue 与 top 的 pct 分母都是它。两张图
 * 各算各的分母（§5.5）—— 时间与字节不可比。 */
static uint64_t prof_unit_total(const ProfUnit *u, const ProfSnapshot *s) {
    return u->alloc ? s->total_bytes : s->total_ns / 1000;
}

/* 排序快照（原地）。在锁外做，而且排不排、按哪个权重排由调用方定：终局
 * dump 排（照改前 prof_finish：qsort 在写盘前），活体/ inspect dump 不排
 * （照改前 prof_dump_snapshot，文件逐字节不变）。 */
static void prof_sort_snapshot(ProfSnapshot *s, const ProfUnit *u) {
    if (s->count < 2)
        return;
    qsort(s->entries, (size_t)s->count, sizeof(ProfEntry),
          u->alloc ? cmp_entry_bytes_desc : cmp_entry_ns_desc);
}

/* jc sink into the dump FILE* — the frames array is the only place prof
 * JSON carries strings (fn names), so one wrapper serves all of it. */
static void prof_file_put(void *ctx, const char *s, int n) { fwrite(s, 1, (size_t)n, (FILE *)ctx); }

static void prof_write_json(FILE *f, const VM *vm, const ProfSnapshot *s, const ProfUnit *u) {
    /* pass 1: intern unique frame names */
    const char **names = NULL;
    int nnames = 0, ncap = 0;
    for (int i = 0; i < s->count; i++) {
        const ProfEntry *e = &s->entries[i];
        for (int d = 0; d < e->depth; d++)
            prof_intern_frame(vm, &names, &nnames, &ncap, e->frames[d]);
    }

    fprintf(f, "{\n");
    fprintf(f, "  \"$schema\": \"https://www.speedscope.app/file-format-schema.json\",\n");
    fprintf(f, "  \"shared\": {\n");
    fprintf(f, "    \"frames\": [\n");
    for (int i = 0; i < nnames; i++) {
        fprintf(f, "      {\"name\": ");
        /* lib/json_core.h's shared escape (issue #672): the old inline loop
         * only escaped " \ — a frame name with a control character (a
         * symbol come from generated code) produced invalid speedscope
         * JSON; now it gets the canonical \u00xx form. */
        jc_json_string(prof_file_put, f, names[i], (int)strlen(names[i]));
        fprintf(f, "}%s\n", i + 1 < nnames ? "," : "");
    }
    fprintf(f, "    ]\n");
    fprintf(f, "  },\n");
    fprintf(f, "  \"profiles\": [\n");
    fprintf(f, "    {\n");
    fprintf(f, "      \"type\": \"sampled\",\n");
    fprintf(f, "      \"name\": \"tinyactor\",\n");
    fprintf(f, "      \"unit\": \"%s\",\n", u->unit);
    fprintf(f, "      \"startValue\": 0,\n");
    fprintf(f, "      \"endValue\": %llu,\n", (unsigned long long)prof_unit_total(u, s));
    fprintf(f, "      \"samples\": [\n");
    for (int i = 0; i < s->count; i++) {
        const ProfEntry *e = &s->entries[i];
        fprintf(f, "        [");
        /* frames[] is leaf..root; speedscope wants root..leaf */
        for (int d = e->depth - 1; d >= 0; d--) {
            int fid = e->frames[d];
            const char *name = prof_fn_name(vm, fid);
            char fallback[32];
            if (!name) {
                snprintf(fallback, sizeof(fallback), "fn#%d", fid);
                name = fallback;
            }
            int idx = -1;
            for (int k = 0; k < nnames; k++) {
                if (strcmp(names[k], name) == 0) {
                    idx = k;
                    break;
                }
            }
            fprintf(f, "%s%d%s", d == e->depth - 1 ? "" : ",", idx, d > 0 ? " " : "");
        }
        fprintf(f, "]%s\n", i + 1 < s->count ? "," : "");
    }
    fprintf(f, "      ],\n");
    fprintf(f, "      \"weights\": [\n");
    for (int i = 0; i < s->count; i++) {
        fprintf(f, "        %llu%s\n", (unsigned long long)prof_unit_weight(u, &s->entries[i]),
                i + 1 < s->count ? "," : "");
    }
    fprintf(f, "      ]\n");
    fprintf(f, "    }\n");
    fprintf(f, "  ],\n");
    fprintf(f, "  \"activeProfileIndex\": 0\n");
    fprintf(f, "}\n");
    for (int i = 0; i < nnames; i++)
        free((void *)names[i]); /* strdup'd by prof_intern_frame */
    free(names);
}

static void prof_write_folded(FILE *f, const VM *vm, const ProfSnapshot *s, const ProfUnit *u) {
    for (int i = 0; i < s->count; i++) {
        const ProfEntry *e = &s->entries[i];
        /* frames[] is leaf..root; folded format wants root..leaf */
        for (int d = e->depth - 1; d >= 0; d--) {
            const char *name = prof_fn_name(vm, e->frames[d]);
            if (!name)
                fprintf(f, "fn#%d", e->frames[d]);
            else
                fprintf(f, "%s", name);
            if (d > 0)
                fputc(';', f);
        }
        fprintf(f, " %llu\n", (unsigned long long)prof_unit_weight(u, e));
    }
}

static void prof_print_summary(const VM *vm, const ProfSnapshot *s) {
    if (s->total_ns == 0) {
        fprintf(stderr, "profiler: no samples collected\n");
        return;
    }
    double total_ms = (double)s->total_ns / 1e6;
    uint64_t wall_ns = prof_now_ns() - s->wall_start_ns;
    fprintf(stderr,
            "profiler: %llu samples, %.1f ms TA execution time "
            "(%.1f ms wall; sampling covers the run loop, not image load)\n",
            (unsigned long long)s->total_samples, total_ms, (double)wall_ns / 1e6);

    /* aggregate per-fn_id SELF time (leaf frames only) across all stacks —
     * standard profiler semantics: never exceeds 100%. Inclusive view is
     * in the flame graph itself. */
    uint64_t *fn_total = calloc((size_t)vm->fn_count, sizeof(uint64_t));
    int *fn_idx = malloc((size_t)vm->fn_count * sizeof(int));
    if (!fn_total || !fn_idx) {
        free(fn_total);
        free(fn_idx);
        return;
    }
    for (int i = 0; i < vm->fn_count; i++)
        fn_idx[i] = i;
    for (int i = 0; i < s->count; i++) {
        const ProfEntry *e = &s->entries[i];
        int fid = e->frames[0]; /* leaf = innermost (frames[] is leaf..root) */
        if (fid >= 0 && fid < vm->fn_count)
            fn_total[fid] += e->weight_ns;
    }
    /* sort fn ids by total weight desc */
    for (int i = 0; i < vm->fn_count; i++) {
        for (int j = i + 1; j < vm->fn_count; j++) {
            if (fn_total[fn_idx[j]] > fn_total[fn_idx[i]]) {
                int t = fn_idx[i];
                fn_idx[i] = fn_idx[j];
                fn_idx[j] = t;
            }
        }
    }
    int shown = vm->fn_count < 10 ? vm->fn_count : 10;
    fprintf(stderr, "top-%d by self time:\n", shown);
    for (int i = 0; i < shown; i++) {
        int fid = fn_idx[i];
        if (fn_total[fid] == 0)
            break;
        const char *name = prof_fn_name(vm, fid);
        fprintf(stderr, "  %5.1f%%  %9.1fms  %s\n",
                100.0 * (double)fn_total[fid] / (double)s->total_ns, (double)fn_total[fid] / 1e6,
                name ? name : "?");
    }
    free(fn_total);
    free(fn_idx);
}

/* 写一份报告文件：拼 "<base>.<ext>" 后交给 dump。打不开只报到 stderr ——
 * profiling 输出是可选产物，不该让整个运行失败。quiet = 1 时一行都不打
 * （inspect 的 prof_dump_kinds 要的就是这个：D9 会话里不留 "profiler:"）。 */
static int prof_write_file(
    const char *base, const char *ext, const VM *vm, const ProfSnapshot *s, const ProfUnit *u,
    void (*dump)(FILE *f, const VM *vm, const ProfSnapshot *s, const ProfUnit *u), int quiet) {
    size_t n = strlen(base) + strlen(ext) + 2;
    char *path = malloc(n);
    if (!path)
        return 0;
    snprintf(path, n, "%s.%s", base, ext);
    FILE *f = fopen(path, "w");
    int ok = 0;
    if (f) {
        dump(f, vm, s, u);
        fclose(f);
        ok = 1;
    } else if (!quiet) {
        fprintf(stderr, "profiler: cannot write %s\n", path);
    }
    free(path);
    return ok;
}

/* 拷表（§5.6）：锁内把 entries（含每条 frames 的深拷）、两个总量与
 * ++dump_seq 一次带走，锁外就都不再碰 ps。释放顺序反着来。
 * 等待 ps->lock 的窗口从「整个写盘时长」缩到这里。
 * 失败（malloc）返回 0，out 归零、仍可交给 prof_snapshot_free。 */
int prof_snapshot_take(struct ProfState *ps, ProfSnapshot *out, uint64_t *out_seq) {
    memset(out, 0, sizeof(*out));
    int ok = 1;
    pthread_mutex_lock(&ps->lock);
    uint64_t seq = (uint64_t)(++ps->dump_seq);
    out->total_ns = ps->total_ns;
    out->total_bytes = ps->total_bytes;
    out->total_samples = ps->total_samples;
    out->total_alloc_samples = ps->total_alloc_samples;
    out->wall_start_ns = ps->wall_start_ns;
    int n = ps->entry_count;
    if (n > 0) {
        out->entries = malloc((size_t)n * sizeof(ProfEntry));
        if (!out->entries)
            ok = 0;
        for (int i = 0; ok && i < n; i++) {
            const ProfEntry *src = &ps->entries[i];
            ProfEntry *dst = &out->entries[i];
            *dst = *src;
            dst->frames = NULL;
            out->count = i + 1; /* free 按 count 走：失败时已拷的部分不漏 */
            if (src->depth > 0) {
                dst->frames = malloc((size_t)src->depth * sizeof(int));
                if (!dst->frames) {
                    ok = 0;
                    break;
                }
                memcpy(dst->frames, src->frames, (size_t)src->depth * sizeof(int));
            }
        }
    }
    pthread_mutex_unlock(&ps->lock);
    if (out_seq)
        *out_seq = seq;
    if (!ok) {
        prof_snapshot_free(out);
        return 0;
    }
    return 1;
}

void prof_snapshot_free(ProfSnapshot *s) {
    if (!s)
        return;
    for (int i = 0; i < s->count; i++)
        free(s->entries[i].frames);
    free(s->entries);
    memset(s, 0, sizeof(*s)); /* 幂等：重复调安全 */
}

/* 一张图的两个文件："<base>.json" + "<base>.folded"，各自 fopen（一半失败不
 * 拦另一半 —— 输出是可选产物）。返回两个都写成功 = 1。 */
static int prof_write_pair(const VM *vm, const ProfSnapshot *s, const ProfUnit *u, const char *base,
                           int quiet) {
    int a = prof_write_file(base, "json", vm, s, u, prof_write_json, quiet);
    int b = prof_write_file(base, "folded", vm, s, u, prof_write_folded, quiet);
    return a && b;
}

/* 快照 → <path>.json + <path>.folded（不做摘要、不排序、不释放：采样继续，
 * 与终局 dump 共用同一份状态）。活体 dump 的输出路径由调用方提供
 * （cfunc = TA 传入），终局 dump 沿用 prof_init 的 base。
 * 返回：两个文件都写成功 = 1（调用方据此决定要不要报 "written"）。 */
int prof_dump_snapshot(VM *vm, const char *path) {
    ProfState *ps = atomic_load_explicit(&vm->prof, memory_order_acquire);
    if (!ps)
        return 0;
    ProfSnapshot s;
    if (!prof_snapshot_take(ps, &s, NULL))
        return 0;
    int ok = prof_write_pair(vm, &s, &PROF_UNIT_CPU, path, 0);
    prof_snapshot_free(&s);
    return ok;
}

/* "<dir>/<prefix>-<seq>"（malloc；失败 NULL）。seq 就是快照带出来的 dump_seq，
 * 两种图共用它 —— 同一轮 dump 的 prof-<n> 与 alloc-<n> 一看就成对（§5.5）。 */
static char *prof_seq_path(const char *dir, const char *prefix, uint64_t seq) {
    size_t n = strlen(dir) + strlen(prefix) + 32;
    char *p = malloc(n);
    if (!p)
        return NULL;
    snprintf(p, n, "%s/%s-%llu", dir, prefix, (unsigned long long)seq);
    return p;
}

/* 一条栈的函数名（根→叶，';' 拼）—— malloc 的串，调用方 free。与 folded
 * 同一口径：frames[] 是叶→根，倒着写；未知名字回 fn#<id>。 */
static char *prof_stack_text(const VM *vm, const ProfEntry *e) {
    size_t need = 1;
    for (int d = 0; d < e->depth; d++) {
        const char *nm = prof_fn_name(vm, e->frames[d]);
        need += (nm ? strlen(nm) : 24) + 1;
    }
    char *buf = malloc(need);
    if (!buf)
        return NULL;
    size_t len = 0;
    buf[0] = '\0';
    for (int d = e->depth - 1; d >= 0; d--) {
        const char *nm = prof_fn_name(vm, e->frames[d]);
        const char *sep = d == e->depth - 1 ? "" : ";";
        int w = nm ? snprintf(buf + len, need - len, "%s%s", sep, nm)
                   : snprintf(buf + len, need - len, "%sfn#%d", sep, e->frames[d]);
        if (w < 0)
            break;
        len += (size_t)w;
    }
    return buf;
}

/* top 的一档（一个 kind）：按 u 排序、取前 n 条，把行写进 out（cap 是它的
 * 字节预算）。返回写出的字节数；装不下就停在最后一个完整行（不留半行）。
 * 权重为 0 的条目一律不列（排序后它们都在尾巴上，见循环里的 break）。
 * cap<=1 也一定先把 out 置成空串再返回 0 —— 调用方读 out 永远读到合法串。 */
static int prof_top_kind(const VM *vm, ProfSnapshot *s, const ProfUnit *u, int n, char *out,
                         int cap) {
    if (cap <= 0 || out == NULL)
        return 0;
    out[0] = '\0';
    if (cap == 1 || n <= 0)
        return 0;
    prof_sort_snapshot(s, u);
    uint64_t total = prof_unit_total(u, s);
    const char *kind = u->alloc ? "alloc" : "cpu";
    int len = 0;
    for (int i = 0; i < s->count && i < n; i++) {
        const ProfEntry *e = &s->entries[i];
        uint64_t w = prof_unit_weight(u, e);
        if (w == 0)
            break; /* 已按权重降序：后面全是 0（与 top-10 的取舍一致） */
        char *stack = prof_stack_text(vm, e);
        if (!stack)
            break;
        double pct = total > 0 ? 100.0 * (double)w / (double)total : 0.0;
        int room = cap - len;
        int wrote = snprintf(out + len, (size_t)room, "%s\t%llu\t%.1f\t%s\n", kind,
                             (unsigned long long)w, pct, stack);
        free(stack);
        if (wrote < 0 || wrote >= room) {
            out[len] = '\0'; /* 这一行装不下：撤掉截断的半行 */
            break;
        }
        len += wrote;
    }
    return len;
}

/* inspect 的一轮 dump（§5.6 + §5.5 的 prof.dump）：**一次** prof_snapshot_take
 * 拿到的那一份快照，既写文件又渲染 top —— 两边的分母、样本集、轮次序号全同
 * （这一份快照的 total_ns 就是 top 里 cpu 那个 pct 的分母，alloc 同理）。所以
 * 「写文件」和「出 top」在导出面上只有这一个入口，没有第二条 take 的路。
 * 一行 stderr 都不打（D9）——打不开哪个文件就少写哪个，返回值会说。
 * 空表照写文件（与 prof_write_file / prof_dump_live 同立场：写不写是调用方的
 * 事，渲染器不猜）。
 * 返回：>= 0 = 写出的文件位掩码（PROF_OUT_* 的或，0 = 一个都没写成）；
 *      -1 = 没得 dump（vm->prof == NULL / dir == NULL / 拷表失败）。 */
int prof_dump_kinds(VM *vm, const char *dir, int kinds, int top_n, char *top, int top_cap,
                    uint64_t *out_seq) {
    if (top != NULL && top_cap > 0)
        top[0] = '\0'; /* 没武装 / take 失败也在 out 里留空串 */
    if (dir == NULL || top_cap < 0)
        return -1;
    ProfState *ps = atomic_load_explicit(&vm->prof, memory_order_acquire);
    if (!ps)
        return -1;
    ProfSnapshot s;
    uint64_t seq = 0;
    if (!prof_snapshot_take(ps, &s, &seq))
        return -1;
    if (out_seq != NULL)
        *out_seq = seq;
    static const struct {
        int bit;
        const char *prefix;
        const ProfUnit *unit;
        int json_out;
        int folded_out;
    } map[] = {
        {PROF_CPU, "prof", &PROF_UNIT_CPU, PROF_OUT_CPU_JSON, PROF_OUT_CPU_FOLDED},
        {PROF_ALLOC, "alloc", &PROF_UNIT_ALLOC, PROF_OUT_ALLOC_JSON, PROF_OUT_ALLOC_FOLDED},
    };
    int mask = 0;
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if ((kinds & map[i].bit) == 0)
            continue;
        char *base = prof_seq_path(dir, map[i].prefix, seq);
        if (!base)
            continue;
        if (prof_write_file(base, "json", vm, &s, map[i].unit, prof_write_json, 1))
            mask |= map[i].json_out;
        if (prof_write_file(base, "folded", vm, &s, map[i].unit, prof_write_folded, 1))
            mask |= map[i].folded_out;
        free(base);
    }
    /* top 吃的是上面那一份 s（不再 take、不再动 dump_seq）：一轮 = 一个 n。 */
    if (top != NULL && top_cap > 1 && top_n > 0) {
        int len = 0;
        if (kinds & PROF_CPU)
            len += prof_top_kind(vm, &s, &PROF_UNIT_CPU, top_n, top + len, top_cap - len);
        if (kinds & PROF_ALLOC)
            len += prof_top_kind(vm, &s, &PROF_UNIT_ALLOC, top_n, top + len, top_cap - len);
    }
    prof_snapshot_free(&s);
    return mask;
}

/* SIGUSR2 attach 路径：给「启动时没 --profile / TA_PROF」的进程中途开采样。
 * arm 复用 prof_init（分配 ProfState + 开采样 + 设 out_base）。运行在
 * prof_dump_req 的消费点（worker 正常上下文），与 prof_init / prof_finish
 * 拨 prof_on 的上下文约束一致（见文件头注释）。
 * 这一条是老路（不是 inspect 会话开的），所以把 inspect_armed 标回 0 ——
 * prof_finish 照旧落终端文件 + 打摘要（--profile 与 SIGUSR2 逐字节不变）。 */
void prof_arm(VM *vm, const char *base) {
    if (!prof_arm_kinds(vm, base, PROF_CPU, 0))
        return;
    ProfState *ps = atomic_load_explicit(&vm->prof, memory_order_acquire);
    if (ps)
        atomic_store_explicit(&ps->inspect_armed, 0, memory_order_relaxed);
}

/* 按 kinds 武装（§5.6）：inspect 的 prof.start 与上面的 SIGUSR2 attach 共用
 * 这一份。已有 ProfState 就沿用 —— prof.stop 之后再 prof.start 不重 init、
 * 不重置 out_base/dump_seq（prof_init 的 CAS 本来也会静默丢掉后来者的 base）。
 * 武装即打上「这份状态是 inspect 会话开的」：本入口的调用点只有两个 ——
 * scheduler.c 的 inspect 认领点（不论 kinds）与上面的 prof_arm（它立刻把它
 * 标回去）—— 所以在这里置 1 就同时满足两种口径（含 PROF_ALLOC ⇒ 1；经认领点
 * 进来的 ⇒ 1 无论 kinds），而不必去动 scheduler.c。 */
int prof_arm_kinds(VM *vm, const char *base, int kinds, int alloc_shift) {
    if (!atomic_load_explicit(&vm->prof, memory_order_acquire))
        prof_init(vm, base);
    ProfState *ps = atomic_load_explicit(&vm->prof, memory_order_acquire);
    if (!ps)
        return 0; /* ProfState 没建起来（malloc 失败） */
    atomic_store_explicit(&ps->inspect_armed, 1, memory_order_relaxed);
    /* 两个门严格按 kinds 置：只带 "alloc" 不意味着要付 CPU 采样的钱；
     * 反过来说一条 inspect prof.start 也是两个门的唯一真相（prof.stop 同理，
     * §5.6 叫它直接 atomic_store 两个门）。 */
    atomic_store_explicit(&vm->prof_on, (kinds & PROF_CPU) != 0, memory_order_relaxed);
    if (kinds & PROF_ALLOC) {
        if (alloc_shift < 12)
            alloc_shift = 12; /* 4 KiB：夹取范围 [12,24]，档宽 4 KiB..16 MiB */
        if (alloc_shift > 24)
            alloc_shift = 24;
        atomic_store_explicit(&vm->alloc_prof_shift, alloc_shift, memory_order_relaxed);
    }
    return 1;
}

/* 附加路径的 dump：<dir>/prof-<序号>.{json,folded}，序号 = 本次 attach 会话内
 * 递增（ProfState.dump_seq，跨 dump 不重置）。两次 USR2 可被两个 worker
 * 分别认领，所以序号在 ps->lock 下取，避免同号覆盖。
 * 输出目录来自调用方（TA_PROF_REQ），**不**复用 ps->out_base —— 那是
 * --profile 的文件基名（"<base>.json"），拿它当目录会写成 "<base>/prof-1.json"，
 * 而且 env 给的目录会被无声忽略。 */
void prof_dump_live(VM *vm, const char *dir) {
    ProfState *ps = atomic_load_explicit(&vm->prof, memory_order_acquire);
    if (!ps)
        return;
    ProfSnapshot s;
    uint64_t seq = 0;
    if (!prof_snapshot_take(ps, &s, &seq))
        return; /* 拷表失败：没东西可写 */
    char *path = prof_seq_path(dir, "prof", seq);
    if (path && prof_write_pair(vm, &s, &PROF_UNIT_CPU, path, 0))
        fprintf(stderr, "profiler dump written: %s.{json,folded}\n", path);
    free(path);
    prof_snapshot_free(&s);
}

/* 终局：拷表 → 锁外排序/写盘/摘要 → 释放整份状态。
 * inspect_armed ⇒ 这份状态是 inspect 会话开的（§5.6）：只清表释放 —— 不写
 * 文件、不打摘要，否则一次纯 inspect 会话退出时会多几行 "profiler: …" 并
 * 落一份 prof-live.*（D9 不成立）。 */
void prof_finish(VM *vm) {
    ProfState *ps = atomic_load_explicit(&vm->prof, memory_order_acquire);
    if (!ps)
        return;
    atomic_store_explicit(&vm->prof_on, 0, memory_order_relaxed);
    int inspect = atomic_load_explicit(&ps->inspect_armed, memory_order_relaxed);
    ProfSnapshot s;
    if (prof_snapshot_take(ps, &s, NULL)) {
        if (!inspect) {
            /* 终局 dump 按 CPU 权重降序（照改前：qsort 在写盘前，现在提到锁外）*/
            prof_sort_snapshot(&s, &PROF_UNIT_CPU);
            prof_write_pair(vm, &s, &PROF_UNIT_CPU, ps->out_base, 0);
            prof_print_summary(vm, &s);
        }
        prof_snapshot_free(&s);
    }

    for (int i = 0; i < ps->entry_count; i++)
        free(ps->entries[i].frames);
    free(ps->entries);
    free(ps->slots);
    free(ps->out_base);
    pthread_mutex_destroy(&ps->lock);
    free(ps);
    atomic_store_explicit(&vm->prof, NULL, memory_order_release);
}