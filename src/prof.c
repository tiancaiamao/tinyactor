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
 *
 * prof_on / prof are atomics: SIGUSR2 attach publishes them mid-run from one
 * worker while others sample at budget boundaries. Flag loads are relaxed (a
 * sample just before/after the flip is fine); the pointer is published release
 * and read acquire, so no worker sees a half-built ProfState. When off, the
 * hot loop pays ~zero.
 */

#include "ta.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PROF_MAX_DEPTH 64 /* call-stack frames captured per sample */
#define PROF_HT_INIT_CAP 1024
#define PROF_ENTRY_INIT_CAP 64

typedef struct {
    int *frames; /* fn ids, root..leaf (outermost first) */
    int depth;
    uint64_t weight_ns; /* accumulated block time for this stack */
    uint64_t samples;   /* number of blocks attributed */
} ProfEntry;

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
    uint64_t wall_start_ns; /* prof_init timestamp — for coverage context */
    int dump_seq;           /* attach 会话内 dump 计数：prof-<n> 文件名去重 */
} ProfState;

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
 * report in scheduler.c can share it without --profile. prof_collect uses
 * vm_walk_stack directly; nothing else in this file walks the stack. */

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

static int cmp_entry_desc(const void *a, const void *b) {
    const ProfEntry *ea = a, *eb = b;
    if (ea->weight_ns < eb->weight_ns)
        return 1;
    if (ea->weight_ns > eb->weight_ns)
        return -1;
    return 0;
}

static void prof_write_json(FILE *f, const VM *vm, const ProfState *ps) {
    /* pass 1: intern unique frame names */
    const char **names = NULL;
    int nnames = 0, ncap = 0;
    for (int i = 0; i < ps->entry_count; i++) {
        const ProfEntry *e = &ps->entries[i];
        for (int d = 0; d < e->depth; d++)
            prof_intern_frame(vm, &names, &nnames, &ncap, e->frames[d]);
    }

    fprintf(f, "{\n");
    fprintf(f, "  \"$schema\": \"https://www.speedscope.app/file-format-schema.json\",\n");
    fprintf(f, "  \"shared\": {\n");
    fprintf(f, "    \"frames\": [\n");
    for (int i = 0; i < nnames; i++) {
        fprintf(f, "      {\"name\": \"");
        for (const char *c = names[i]; *c; c++) {
            if (*c == '"' || *c == '\\')
                fputc('\\', f);
            fputc(*c, f);
        }
        fprintf(f, "\"}%s\n", i + 1 < nnames ? "," : "");
    }
    fprintf(f, "    ]\n");
    fprintf(f, "  },\n");
    fprintf(f, "  \"profiles\": [\n");
    fprintf(f, "    {\n");
    fprintf(f, "      \"type\": \"sampled\",\n");
    fprintf(f, "      \"name\": \"tinyactor\",\n");
    fprintf(f, "      \"unit\": \"microseconds\",\n");
    fprintf(f, "      \"startValue\": 0,\n");
    fprintf(f, "      \"endValue\": %llu,\n", (unsigned long long)(ps->total_ns / 1000));
    fprintf(f, "      \"samples\": [\n");
    for (int i = 0; i < ps->entry_count; i++) {
        const ProfEntry *e = &ps->entries[i];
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
        fprintf(f, "]%s\n", i + 1 < ps->entry_count ? "," : "");
    }
    fprintf(f, "      ],\n");
    fprintf(f, "      \"weights\": [\n");
    for (int i = 0; i < ps->entry_count; i++) {
        fprintf(f, "        %llu%s\n", (unsigned long long)(ps->entries[i].weight_ns / 1000),
                i + 1 < ps->entry_count ? "," : "");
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

static void prof_write_folded(FILE *f, const VM *vm, const ProfState *ps) {
    for (int i = 0; i < ps->entry_count; i++) {
        const ProfEntry *e = &ps->entries[i];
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
        fprintf(f, " %llu\n", (unsigned long long)(e->weight_ns / 1000));
    }
}

static void prof_print_summary(const VM *vm, const ProfState *ps) {
    if (ps->total_ns == 0) {
        fprintf(stderr, "profiler: no samples collected\n");
        return;
    }
    double total_ms = (double)ps->total_ns / 1e6;
    uint64_t wall_ns = prof_now_ns() - ps->wall_start_ns;
    fprintf(stderr,
            "profiler: %llu samples, %.1f ms TA execution time "
            "(%.1f ms wall; sampling covers the run loop, not image load)\n",
            (unsigned long long)ps->total_samples, total_ms, (double)wall_ns / 1e6);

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
    for (int i = 0; i < ps->entry_count; i++) {
        const ProfEntry *e = &ps->entries[i];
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
                100.0 * (double)fn_total[fid] / (double)ps->total_ns, (double)fn_total[fid] / 1e6,
                name ? name : "?");
    }
    free(fn_total);
    free(fn_idx);
}

/* 写一份报告文件：拼 "<base>.<ext>" 后交给 dump。打不开只报到 stderr ——
 * profiling 输出是可选产物，不该让整个运行失败。 */
static int prof_write_file(const char *base, const char *ext, const VM *vm, const ProfState *ps,
                           void (*dump)(FILE *f, const VM *vm, const ProfState *ps)) {
    size_t n = strlen(base) + strlen(ext) + 2;
    char *path = malloc(n);
    if (!path)
        return 0;
    snprintf(path, n, "%s.%s", base, ext);
    FILE *f = fopen(path, "w");
    int ok = 0;
    if (f) {
        dump(f, vm, ps);
        fclose(f);
        ok = 1;
    } else {
        fprintf(stderr, "profiler: cannot write %s\n", path);
    }
    free(path);
    return ok;
}

/* 快照 → <path>.json + <path>.folded（不做摘要、不排序、不释放：采样继续，
 * 与终局 dump 共用同一份状态）。每个文件独立 fopen，一半失败不拦另一半 ——
 * 输出是可选产物（prof_write_file 同一立场）。活体 dump 的输出路径由调用方
 * 提供（cfunc = TA 传入），终局 dump 沿用 prof_init 的 base。
 * 返回：两个文件都写成功 = 1（调用方据此决定要不要报 "written"）。 */
int prof_dump_snapshot(VM *vm, const char *path) {
    ProfState *ps = atomic_load_explicit(&vm->prof, memory_order_acquire);
    if (!ps)
        return 0;
    int ok;
    pthread_mutex_lock(&ps->lock);
    ok = prof_write_file(path, "json", vm, ps, prof_write_json) &&
         prof_write_file(path, "folded", vm, ps, prof_write_folded);
    pthread_mutex_unlock(&ps->lock);
    return ok;
}

/* SIGUSR2 attach 路径：给「启动时没 --profile / TA_PROF」的进程中途开采样。
 * arm 复用 prof_init（分配 ProfState + 开采样 + 设 out_base）。运行在
 * prof_dump_req 的消费点（worker 正常上下文），与 prof_init / prof_finish
 * 拨 prof_on 的上下文约束一致（见文件头注释）。 */
void prof_arm(VM *vm, const char *base) { prof_init(vm, base); }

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
    pthread_mutex_lock(&ps->lock);
    int seq = ++ps->dump_seq;
    pthread_mutex_unlock(&ps->lock);
    size_t n = strlen(dir) + 32;
    char *path = malloc(n);
    if (!path)
        return;
    snprintf(path, n, "%s/prof-%d", dir, seq);
    int ok = prof_dump_snapshot(vm, path);
    if (ok)
        fprintf(stderr, "profiler dump written: %s.{json,folded}\n", path);
    free(path);
}

void prof_finish(VM *vm) {
    ProfState *ps = atomic_load_explicit(&vm->prof, memory_order_acquire);
    if (!ps)
        return;
    atomic_store_explicit(&vm->prof_on, 0, memory_order_relaxed);
    pthread_mutex_lock(&ps->lock);

    qsort(ps->entries, (size_t)ps->entry_count, sizeof(ProfEntry), cmp_entry_desc);

    prof_write_file(ps->out_base, "json", vm, ps, prof_write_json);
    prof_write_file(ps->out_base, "folded", vm, ps, prof_write_folded);

    prof_print_summary(vm, ps);
    pthread_mutex_unlock(&ps->lock);

    for (int i = 0; i < ps->entry_count; i++)
        free(ps->entries[i].frames);
    free(ps->entries);
    free(ps->slots);
    free(ps->out_base);
    pthread_mutex_destroy(&ps->lock);
    free(ps);
    atomic_store_explicit(&vm->prof, NULL, memory_order_release);
}