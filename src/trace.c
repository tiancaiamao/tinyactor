/* trace.c — VM flight recorder（TA_TRACE=1 开启）
 *
 * 动机（#472 复盘）：「runtime 里发生了什么」此前没有出口——GC 停顿、
 * actor 调度片、消息流、崩溃都只有 stderr 断面。本文件是进程内环形缓冲：
 * 关闭时 hook 是一次 TLS 空判分支，零分配零输出；开启后每 worker 一条
 * 定长 SPSC ring，满则覆盖，内存有界（默认 6.3 MiB/worker）。dump 为
 * {"traceEvents":[...]} 包装的 Chrome trace JSON（trace_processor 不认 NDJSON，
 * 一行一事件会被静默吞成 0 事件），与业务 trace（ai6）同一 viewer。
 *
 * 事件目录（ABI：事件名与参数语义是消费脚本的契约，只增不改）：
 *   SPAWN(parent, child)   SEND(from, to)   DIE(pid, reason_sym|-1)
 *   RUN(pid, dur_ns)       PARK(pid)        GC(pid, live_bytes, dur_ns)
 *
 * 并发模型：每 worker 一条 ring，写者唯一（本 worker 线程），寻址走
 * _Thread_local ring 指针 —— 记录路径无锁、无共享原子（仅单写者发布序）。
 * dump 与写并发：slot 带 1 字节世代号做 seqlock，读者世代不符即跳过该
 * 事件（撕裂容忍是明确的取舍：诊断采样允许丢点，不允许加锁到热路径）。
 *
 * 已知边界：entry proc 的 spawn 发生在 worker 池启动前（main.c），不记录；
 * abort() 类硬崩（arena exhausted）进程直接死，atexit 不跑，无 dump。
 */
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ta.h"

#define TRACE_RING_CAP (1u << 18) /* 262144 事件 × 24B = 6.3 MiB / worker */

enum {
    EV_SPAWN,
    EV_SEND,
    EV_DIE,
    EV_RUN,
    EV_PARK,
    EV_GC,
};

typedef struct {
    int64_t ts; /* 相对纪元（trace_init 时刻）的 ns */
    int32_t a, b, c;
    uint8_t kind;
    _Atomic uint8_t gen; /* = 绝对序号 / cap（mod 256），seqlock 读校验 */
    uint16_t pad;
} TraceEv; /* 24B */

struct TraceRing {
    _Atomic uint64_t n; /* 已写入事件总数（唯一写者递增） */
    uint32_t cap;
    TraceEv *ev;
    int64_t t0;
};

/* 单 VM per 进程（tavm / C 宿主都只建一个 VM）。signal handler 与 atexit
 * 需要脱离调用链拿到 VM —— 与 lib/cov.c 的 atexit 同款取舍。 */
static struct {
    VM *vm;
    int64_t t0;
    int dumped;
} g_trace;

static _Thread_local TraceRing *tls_ring;

#ifdef SIGUSR1
static void trace_sigusr1(int sig) {
    (void)sig;
    /* TA_TRACE 未设时 g_trace.vm 为 NULL，判空 no-op —— handler 无条件注册
     * （见 trace_init），不能在这里解引用空指针。 */
    if (g_trace.vm)
        atomic_store(&g_trace.vm->trace_dump_req, 1);
}
#endif

void trace_atexit_dump(void);
#ifdef SIGUSR1
static void trace_sigusr1(int sig);
#endif

static int64_t mono_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

/* ---- 记录（热路径）---- */

static void ev(TraceRing *r, int kind, int32_t a, int32_t b, int32_t c) {
    uint64_t i = atomic_load_explicit(&r->n, memory_order_relaxed);
    TraceEv *s = &r->ev[i % r->cap];
    /* seqlock 写序：先失效（gen=0），再写 payload，最后发布新世代 ——
     * 读者在 payload 写入中途只会看到 gen==0，不可能拿到半新半旧。 */
    atomic_store_explicit(&s->gen, 0, memory_order_relaxed);
    s->ts = mono_now_ns() - r->t0;
    s->a = a;
    s->b = b;
    s->c = c;
    s->kind = (uint8_t)kind;
    atomic_store_explicit(&s->gen, (uint8_t)((i / r->cap) & 0xffu), memory_order_release);
    atomic_store_explicit(&r->n, i + 1, memory_order_release);
}

void trace_spawn(int parent, int child) {
    TraceRing *r = tls_ring;
    if (r)
        ev(r, EV_SPAWN, parent, child, 0);
}

void trace_send(int from, int to) {
    TraceRing *r = tls_ring;
    if (r)
        ev(r, EV_SEND, from, to, 0);
}

void trace_die(int pid, int reason) {
    TraceRing *r = tls_ring;
    if (r)
        ev(r, EV_DIE, pid, reason, 0);
}

void trace_park(int pid) {
    TraceRing *r = tls_ring;
    if (r)
        ev(r, EV_PARK, pid, 0, 0);
}

/* t0 = 0 表示记录关闭（trace_now 返回 0），end/gc 相应跳过。 */
int64_t trace_now(void) { return tls_ring ? mono_now_ns() : 0; }

/* 时长字段是 int32 ns（>2.1s 截为 INT32_MAX，不回绕成负数）。 */
static int32_t dur_ns(int64_t t0) {
    int64_t d = mono_now_ns() - t0;
    return d > INT32_MAX ? INT32_MAX : (int32_t)d;
}

void trace_run_end(int pid, int64_t t0) {
    TraceRing *r = tls_ring;
    if (r && t0)
        ev(r, EV_RUN, pid, 0, dur_ns(t0));
}

void trace_gc(int pid, int live, int64_t t0) {
    TraceRing *r = tls_ring;
    if (r && t0)
        ev(r, EV_GC, pid, live, dur_ns(t0));
}

/* ---- 生命周期 ---- */

void trace_init(VM *vm) {
    const char *s = getenv("TA_TRACE");
    if (s && *s && strcmp(s, "0") != 0) {
        g_trace.vm = vm;
        g_trace.t0 = mono_now_ns();
        atexit(trace_atexit_dump);
    }
#ifdef SIGUSR1
    /* handler 无条件注册：SIGUSR1 的默认处置是终止进程。曾只在 TA_TRACE
     * 设了才注册 —— 未设时对进程发 USR1（比如想抓 dump）会直接把 VM 杀死
     * （2026-12-11 实测事故：长跑 tavm 现场丢失）。判空 handler 下未设
     * TA_TRACE 时是安全的 no-op。 */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = trace_sigusr1;
    sigaction(SIGUSR1, &sa, NULL);
#endif
}

void trace_pool_alloc(VM *vm, int count) {
    if (!g_trace.vm || count <= vm->trace_rings_count)
        return;
    TraceRing **rings = realloc(vm->trace_rings, (size_t)count * sizeof(TraceRing *));
    if (!rings)
        return;
    for (int i = vm->trace_rings_count; i < count; i++) {
        TraceRing *r = calloc(1, sizeof(TraceRing));
        if (r && (r->ev = malloc(TRACE_RING_CAP * sizeof(TraceEv)))) {
            r->cap = TRACE_RING_CAP;
            r->t0 = g_trace.t0;
            atomic_store(&r->n, 0);
            rings[i] = r;
        } else {
            /* 分配失败 = 该 worker 无 ring（tls_ring NULL，hook 自动空转），
             * 不 fatal：观测设施不能反过来杀死被观测的程序。 */
            free(r);
            rings[i] = NULL;
        }
    }
    vm->trace_rings = rings;
    vm->trace_rings_count = count;
}

void trace_bind(VM *vm, int idx) {
    tls_ring = (idx < vm->trace_rings_count) ? vm->trace_rings[idx] : NULL;
}

void trace_free(VM *vm) {
    if (g_trace.vm != vm)
        return;
    if (!g_trace.dumped) {
        g_trace.dumped = 1;
        trace_dump(vm); /* 正常收场：释放前落盘 */
    }
    g_trace.vm = NULL;
    for (int i = 0; i < vm->trace_rings_count; i++) {
        if (vm->trace_rings[i]) {
            free(vm->trace_rings[i]->ev);
            free(vm->trace_rings[i]);
        }
    }
    free(vm->trace_rings);
    vm->trace_rings = NULL;
    vm->trace_rings_count = 0;
}

/* ---- dump：perfetto jsonl ---- */

static int ev_cmp(const void *x, const void *y) {
    int64_t a = ((const TraceEv *)x)->ts, b = ((const TraceEv *)y)->ts;
    return a < b ? -1 : a > b ? 1 : 0;
}

static void ev_print(FILE *f, const TraceEv *e) {
    /* Chrome trace events 格式（ts/dur 单位 µs）；tid = actor pid。
     * 不带尾随换行：dump 处以 "," 分隔后包进 {"traceEvents":[...]}。 */
    double us = (double)e->ts / 1000.0;
    switch (e->kind) {
    case EV_RUN:
        fprintf(f,
                "{\"ph\":\"X\",\"cat\":\"sched\",\"name\":\"run\",\"pid\":1,"
                "\"tid\":%d,\"ts\":%.1f,\"dur\":%.1f}",
                e->a, us, (double)e->c / 1000.0);
        break;
    case EV_GC:
        fprintf(f,
                "{\"ph\":\"i\",\"cat\":\"sched\",\"name\":\"gc\",\"pid\":1,"
                "\"tid\":%d,\"ts\":%.1f,\"args\":{\"live\":%d,\"dur_us\":%.1f}}",
                e->a, us, e->b, (double)e->c / 1000.0);
        break;
    case EV_SEND:
        fprintf(f,
                "{\"ph\":\"i\",\"cat\":\"sched\",\"name\":\"send\",\"pid\":1,"
                "\"tid\":%d,\"ts\":%.1f,\"args\":{\"to\":%d}}",
                e->a, us, e->b);
        break;
    case EV_SPAWN:
        fprintf(f,
                "{\"ph\":\"i\",\"cat\":\"sched\",\"name\":\"spawn\",\"pid\":1,"
                "\"tid\":%d,\"ts\":%.1f,\"args\":{\"child\":%d}}",
                e->a, us, e->b);
        break;
    case EV_DIE:
        fprintf(f,
                "{\"ph\":\"i\",\"cat\":\"sched\",\"name\":\"die\",\"pid\":1,"
                "\"tid\":%d,\"ts\":%.1f,\"args\":{\"reason\":%d}}",
                e->a, us, e->b);
        break;
    case EV_PARK:
        fprintf(f,
                "{\"ph\":\"i\",\"cat\":\"sched\",\"name\":\"park\",\"pid\":1,"
                "\"tid\":%d,\"ts\":%.1f}",
                e->a, us);
        break;
    }
}

void trace_dump(VM *vm) {
    if (!vm->trace_rings)
        return;
    /* 第一趟只做快照：记下每条 ring 的 n，总量与第二趟的读界一致 ——
     * 写者活跃时重读 n 会超出 all 的容量（review #604 P1，实测越界）。 */
    uint64_t *snaps = malloc((size_t)vm->trace_rings_count * sizeof(uint64_t));
    if (!snaps)
        return;
    int total = 0;
    for (int i = 0; i < vm->trace_rings_count; i++) {
        TraceRing *r = vm->trace_rings[i];
        uint64_t n = r ? atomic_load_explicit(&r->n, memory_order_acquire) : 0;
        snaps[i] = n;
        total += (int)(n < r->cap ? n : r->cap);
    }
    if (total == 0) {
        free(snaps);
        return;
    }
    /* 全量收集 + 按时间排序：跨 worker 的因果顺序才有读头。诊断工具，
     * 最坏 ~6.3 MiB × nworkers 的临时数组，不为其做增量流式。 */
    TraceEv *all = malloc((size_t)total * sizeof(TraceEv));
    if (!all) {
        fprintf(stderr, "trace: dump OOM, skipped\n");
        free(snaps);
        return;
    }
    int cnt = 0;
    for (int i = 0; i < vm->trace_rings_count; i++) {
        TraceRing *r = vm->trace_rings[i];
        if (!r)
            continue;
        uint64_t n = snaps[i]; /* 读界用快照，不重读（见上） */
        uint64_t lo = n > r->cap ? n - r->cap : 0;
        for (uint64_t j = lo; j < n; j++) {
            TraceEv *s = &r->ev[j % r->cap];
            uint8_t want = (uint8_t)((j / r->cap) & 0xffu);
            if (atomic_load_explicit(&s->gen, memory_order_acquire) != want)
                continue;
            TraceEv e = *s; /* 撕裂再核：拷贝后世代变了就丢弃这条 */
            if (atomic_load_explicit(&s->gen, memory_order_acquire) != want)
                continue;
            all[cnt++] = e;
        }
    }
    free(snaps);
    qsort(all, (size_t)cnt, sizeof(TraceEv), ev_cmp);
    const char *dir = getenv("TA_TRACE_DUMP_DIR");
    FILE *f = stderr;
    char path[512];
    if (dir && *dir) {
        snprintf(path, sizeof path, "%s/trace.jsonl", dir);
        f = fopen(path, "w");
        if (!f) {
            fprintf(stderr, "trace: dump open failed: %s\n", path);
            free(all);
            return;
        }
    }
    /* 包裹为合法 Chrome trace JSON（与 ai6 R8.24 同因同修）：NDJSON 会被
     * trace_processor 静默吞成 0 事件。 */
    fprintf(f, "{\"traceEvents\":[");
    for (int i = 0; i < cnt; i++) {
        if (i)
            fputc(',', f);
        ev_print(f, &all[i]);
    }
    fprintf(f, "\n]}");
    if (f == stderr) {
        fputc('\n', stderr);
        fflush(stderr);
    } else
        fclose(f);
    free(all);
}

void trace_atexit_dump(void) {
    /* fatal() 直接 exit(1)，vm_free 不跑：靠 atexit 兜底落盘。vm_free 已
     * dump 过则这里跳过（dumped 标志在 vm 释放前置位，无 UAF）。 */
    if (g_trace.vm && !g_trace.dumped) {
        g_trace.dumped = 1;
        trace_dump(g_trace.vm);
    }
}