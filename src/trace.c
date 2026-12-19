/* trace.c — 统一事件流 sink（默认关，TA 侧 trace.set_sink 显式打开）
 *
 * 设计见 docs/trace-design.md。形态抄 Erlang trace_port(file,{wrap,...})：
 * 全进程一条文件环 + 单写者线程（C 层，不是 actor）。业务事件与 runtime
 * 六类事件共用同一 sink；runtime 事件 payload 定长 12B，热路径零分配。
 *
 * 字节布局（tools/trace_decode.c 按此解码；改这里必须同步改解码器）：
 *
 *   文件头 64B（每个文件都写）:
 *     0  8  magic "TATRACE1"            （无 NUL）
 *     8  4  uint32 LE  format version = 1
 *     12 4  uint32 LE  header size = 64
 *     16 8  int64  LE  epoch ns   (CLOCK_REALTIME, set_sink 时刻)
 *     24 8  int64  LE  mono ns    (CLOCK_MONOTONIC, set_sink 时刻)
 *     32 8  uint64 LE  file seq
 *     40 24 reserved (zero)
 *
 *   记录 = 16B 信封 + payload（小端）:
 *     0  8  int64  LE  ts ns（相对文件头 mono 锚点）
 *     8  4  uint32 LE  payload 字节数
 *     12 2  uint16 LE  kind
 *     14 2  uint16 LE  reserved
 *     16 .. payload
 *
 *   kind: 1 SPAWN(parent,child)  2 SEND(from,to)  3 DIE(pid,reason)
 *         4 RUN(pid,_,dur_ns)   5 PARK(pid)      6 GC(pid,live,dur_ns)
 *         7 BUSINESS(原始 JSON 字符串)  8 DROP(delta,0,0)
 *         9 SPAN(B/E business payload; also copied to trace-spans.bin)
 *   runtime / drop payload = 3 × int32 LE = 12B；BUSINESS payload  opaque。
 *   kind = 0 是队列环形边界的 skip 记录（payload 是 pad-16 字节），不入文件。
 *
 *   trace-spans.bin uses the same header/record format but is append-only.
 *   SPAN records survive ring rotation; the decoder dedupes their copies.
 *
 * 并发：每 worker 一条有界 SPSC 字节队列（生产者 = 该 worker，消费者 =
 * 唯一写者线程），全进程 inflight 字节数以 CAS 限流；满则丢弃 + 计数，
 * 写者恢复时补一条 DROP 记录。热路径不持锁；flush 是 condvar 握手，
 * 排空所有队列后 fsync（只给测试断言 / 关停路径用）。
 *
 * 活进程可读：写者线程按时间门（TRACE_FLUSH_NS）把攒下的 stdio 缓冲 fflush
 * 一次（只 fflush 不 fsync）——首批立刻、长 burst 期间每 ≤100 ms 一次、
 * 最后一批在追平后门开时落盘；闲着且没有待刷字节时零 syscall。
 * 任一记录的滞后上界 ≈ TRACE_FLUSH_NS + 一轮 drain，与后面还有没有事件无关。
 * 生产者的每条记录仍然零 I/O。
 */
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "ta.h"

#define TRACE_MAGIC "TATRACE1"
#define TRACE_VERSION 1u
#define TRACE_HEADER 64u
#define TRACE_REC_HDR 16u
#define TRACE_RUNTIME_PAYLOAD 12u
#define TRACE_DEFAULT_COUNT 4
#define TRACE_DEFAULT_SIZE (1u << 20) /* 4 × 1 MiB 总预算 */
#define TRACE_QUEUE_CAP (1u << 16)    /* 每 worker 64 KiB 字节环 */
#define TRACE_LEDGER_NAME "trace-spans.bin"
/* 写者线程两次 fflush 之间最小间隔：时间门（不是每批）⇒ 稳态下算记录速率
 * 无关，最多 10 次/秒 syscall；这也是「活进程可读」的滞后预算。 */
#define TRACE_FLUSH_NS (100 * 1000000LL)

typedef enum {
    TR_SPAWN = 1,
    TR_SEND,
    TR_DIE,
    TR_RUN,
    TR_PARK,
    TR_GC,
    TR_BIZ,
    TR_DROP,
    TR_SPAN,
} TraceKind;

struct TraceQueue {
    _Atomic uint64_t claim;     /* 生产者预留到的字节位置 */
    _Atomic uint64_t published; /* 写完 payload 后 release，写者 consume */
    _Atomic uint64_t tail;      /* 写者推进 */
    _Atomic(TraceSink *) sink;  /* NULL = 未打开；热路径一次空判 */
    uint32_t cap;
    unsigned char *buf;
};

struct TraceSink {
    char *dir;
    int count;
    uint64_t file_size;
    FILE *f;
    FILE *ledger;
    char *fname;
    char *ledger_name;
    uint64_t seq;
    /* 上一次 fflush 的时刻（mono_ns）。写者线程独占；0 = 还没刷过 ⇒ 第一批
     * 记录立刻落盘（mono_ns 是开机以来的纳秒，恒大于 TRACE_FLUSH_NS）。 */
    int64_t last_flush_ns;
    /* 上次 fflush 之后是否写过字节。写者线程独占；闲时靠它跳过 syscall。 */
    int pending;
    /* 当前文件已写字节。writer 线程独占写，内省模块（trace.status）在
     * 另一条线程上读 ⇒ 必须原子（relaxed 就够：它只是个计数，不守任何
     * 不变量）。原本是普通 uint64，内省模块读它就是 data race。 */
    _Atomic uint64_t file_bytes;
    int64_t epoch_ns, mono_ns;
    int64_t budget, max_payload;
    _Atomic unsigned groups;
    _Atomic uint64_t dropped, reported;
    _Atomic int64_t inflight;
    _Atomic int stop, flush_req;
    _Atomic uint64_t flush_seq, flush_done;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t writer;
    int writer_started;
    TraceQueue **queues;
    int nqueues;
};

static _Thread_local TraceQueue *tls_queue;

static int64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static int64_t real_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

/* ---- 生产者热路径 ---- */

static void enqueue(TraceSink *s, const void *payload, uint32_t len, TraceKind kind) {
    uint32_t total = TRACE_REC_HDR + len;
    if (len > s->max_payload) {
        atomic_fetch_add_explicit(&s->dropped, 1, memory_order_relaxed);
        return;
    }
    TraceQueue *q = tls_queue;
    /* 跨环形边界：多留 pad 字节写一条 kind=0 的 skip，写者据此跳到边界。 */
    int64_t reserve = total;
    uint64_t h = atomic_load_explicit(&q->claim, memory_order_relaxed);
    uint32_t off = (uint32_t)(h & (q->cap - 1));
    if (off + total > q->cap)
        reserve += q->cap - off;

    int64_t n = atomic_load_explicit(&s->inflight, memory_order_relaxed);
    for (;;) {
        if (n + reserve > s->budget) {
            atomic_fetch_add_explicit(&s->dropped, 1, memory_order_relaxed);
            return;
        }
        if (atomic_compare_exchange_weak_explicit(&s->inflight, &n, n + reserve,
                                                  memory_order_relaxed, memory_order_relaxed))
            break;
    }
    for (;;) {
        uint64_t tail = atomic_load_explicit(&q->tail, memory_order_acquire);
        if (h - tail + (uint64_t)reserve > q->cap) {
            atomic_fetch_sub_explicit(&s->inflight, reserve, memory_order_relaxed);
            atomic_fetch_add_explicit(&s->dropped, 1, memory_order_relaxed);
            return;
        }
        if (atomic_compare_exchange_weak_explicit(&q->claim, &h, h + (uint64_t)reserve,
                                                  memory_order_relaxed, memory_order_relaxed))
            break;
    }

    unsigned char *dst = q->buf + off;
    if (reserve != (int64_t)total) {
        uint32_t pad = (uint32_t)reserve - total;
        if (pad >= TRACE_REC_HDR) {
            unsigned char skip[TRACE_REC_HDR] = {0};
            uint32_t skip_len = pad - TRACE_REC_HDR;
            uint16_t k = 0;
            memcpy(skip + 8, &skip_len, 4);
            memcpy(skip + 12, &k, 2);
            memcpy(dst, skip, TRACE_REC_HDR);
        }
        /* pad == cap - off：跳过尾部到环首，不能写到 buf+cap（越界）。 */
        dst = q->buf;
    }
    int64_t ts = mono_ns() - s->mono_ns;
    uint32_t plen = len;
    uint16_t k = (uint16_t)kind, zero = 0;
    memcpy(dst, &ts, 8);
    memcpy(dst + 8, &plen, 4);
    memcpy(dst + 12, &k, 2);
    memcpy(dst + 14, &zero, 2);
    if (len)
        memcpy(dst + TRACE_REC_HDR, payload, len);
    /* payload 写完才发布：写者 acquire 到这里就能安全 memcpy 整条记录。 */
    atomic_store_explicit(&q->published, h + (uint64_t)reserve, memory_order_release);
}

static void emit_rec(TraceKind kind, const void *payload, uint32_t len, unsigned group) {
    TraceQueue *q = tls_queue;
    if (!q)
        return;
    /* acquire：sink 的字段（f/budget/mono_ns…）是建 sink 的那条线程写完
     * 才 release 发指针的，relaxed 读就会和那些写构成 data race（TSAN 实报）。 */
    TraceSink *s = atomic_load_explicit(&q->sink, memory_order_acquire);
    if (!s || (group && !(atomic_load_explicit(&s->groups, memory_order_relaxed) & group)))
        return;
    enqueue(s, payload, len, kind);
}

void trace_spawn(int parent, int child) {
    int32_t v[3] = {parent, child, 0};
    emit_rec(TR_SPAWN, v, sizeof v, TRACE_GROUP_SCHED);
}

void trace_send(int from, int to) {
    int32_t v[3] = {from, to, 0};
    emit_rec(TR_SEND, v, sizeof v, TRACE_GROUP_SCHED);
}

void trace_die(int pid, int reason) {
    int32_t v[3] = {pid, reason, 0};
    emit_rec(TR_DIE, v, sizeof v, TRACE_GROUP_SCHED);
}

void trace_park(int pid) {
    int32_t v[3] = {pid, 0, 0};
    emit_rec(TR_PARK, v, sizeof v, TRACE_GROUP_SCHED);
}

int64_t trace_now(void) {
    TraceQueue *q = tls_queue;
    if (!q)
        return 0;
    TraceSink *s = atomic_load_explicit(&q->sink, memory_order_acquire);
    return s ? mono_ns() - s->mono_ns : 0;
}

/* t0 = 0 表示 trace_now 记录关闭时（sink 未开）的跳过哨兵。
 * trace_now 与这里都用相对 sink 锚点的时钟，不能混用绝对 mono_ns。 */
static int32_t elapsed_ns(int64_t t0) {
    int64_t d = trace_now() - t0;
    if (d < 0)
        d = 0;
    return d > INT32_MAX ? INT32_MAX : (int32_t)d;
}

void trace_run_end(int pid, int64_t t0) {
    if (!t0)
        return;
    int32_t v[3] = {pid, 0, elapsed_ns(t0)};
    emit_rec(TR_RUN, v, sizeof v, TRACE_GROUP_SCHED);
}

void trace_gc(int pid, int live, int64_t t0) {
    if (!t0)
        return;
    int32_t v[3] = {pid, live, elapsed_ns(t0)};
    emit_rec(TR_GC, v, sizeof v, TRACE_GROUP_GC);
}

/* ---- 写者线程 ---- */

static void write_header(FILE *f, int64_t epoch_ns, int64_t mono_ns, uint64_t seq) {
    unsigned char h[TRACE_HEADER] = {0};
    memcpy(h, TRACE_MAGIC, 8);
    uint32_t version = TRACE_VERSION, hsize = TRACE_HEADER;
    memcpy(h + 8, &version, 4);
    memcpy(h + 12, &hsize, 4);
    memcpy(h + 16, &epoch_ns, 8);
    memcpy(h + 24, &mono_ns, 8);
    memcpy(h + 32, &seq, 8);
    fwrite(h, 1, sizeof h, f);
}

static void write_file_header(TraceSink *s) {
    write_header(s->f, s->epoch_ns, s->mono_ns, s->seq);
    atomic_store_explicit(&s->file_bytes, TRACE_HEADER, memory_order_relaxed);
    /* 文件头立刻交给 OS：ring 文件从被创建那一刻起就是一份合法的（空）trace
     * 文件，活进程期间 decode 不会再撞「too short for a header」。 */
    fflush(s->f);
}

static void rotate_file(TraceSink *s) {
    if (s->f)
        fclose(s->f);
    s->seq = (s->seq + 1) % (uint64_t)s->count;
    size_t n = strlen(s->dir) + 40;
    char *name = malloc(n);
    if (!name) {
        s->f = NULL;
        return;
    }
    snprintf(name, n, "%s/trace-%06llu.bin", s->dir, (unsigned long long)s->seq);
    free(s->fname);
    s->fname = name;
    s->f = fopen(name, "wb");
    if (s->f)
        write_file_header(s);
    else
        fprintf(stderr, "trace: cannot open %s: %s\n", name, strerror(errno));
}

static void write_record(TraceSink *s, const unsigned char *rec, uint32_t len) {
    if (!s->f)
        return;
    uint64_t used = atomic_load_explicit(&s->file_bytes, memory_order_relaxed);
    if (used + len > s->file_size) {
        rotate_file(s);
        /* 新文件的 header 已把计数重置过，必须重新读，不能沿用旧的 used。 */
        used = atomic_load_explicit(&s->file_bytes, memory_order_relaxed);
    }
    if (!s->f)
        return;
    fwrite(rec, 1, len, s->f);
    s->pending = 1;
    atomic_store_explicit(&s->file_bytes, used + len, memory_order_relaxed);
}

/* Append-only span ledger: never rotates, so B/E metadata outlives the ring. */
static void write_ledger(TraceSink *s, const unsigned char *rec, uint32_t len) {
    if (s->ledger) {
        fwrite(rec, 1, len, s->ledger);
        s->pending = 1;
    }
}

/* 消费一条队列字节；返回是否推动了 tail。 */
static int drain_one(TraceSink *s, TraceQueue *q) {
    uint64_t tail = atomic_load_explicit(&q->tail, memory_order_relaxed);
    uint64_t head = atomic_load_explicit(&q->published, memory_order_acquire);
    if (head == tail)
        return 0;
    uint32_t off = (uint32_t)(tail & (q->cap - 1));
    uint64_t step;
    if (q->cap - off < TRACE_REC_HDR) {
        step = q->cap - off; /* 尾部不足一个信封：跳到环起点 */
    } else {
        unsigned char env[TRACE_REC_HDR], *rec;
        memcpy(env, q->buf + off, TRACE_REC_HDR);
        uint16_t kind;
        uint32_t len;
        memcpy(&kind, env + 12, 2);
        memcpy(&len, env + 8, 4);
        step = TRACE_REC_HDR + len;
        if (kind != 0 && step <= (uint64_t)TRACE_REC_HDR + (uint64_t)s->max_payload &&
            step <= head - tail) {
            rec = malloc((size_t)step);
            if (rec) {
                memcpy(rec, env, TRACE_REC_HDR);
                memcpy(rec + TRACE_REC_HDR, q->buf + off + TRACE_REC_HDR, len);
                write_record(s, rec, (uint32_t)step);
                if (kind == TR_SPAN)
                    write_ledger(s, rec, (uint32_t)step);
                free(rec);
            }
        }
    }
    atomic_store_explicit(&q->tail, tail + step, memory_order_release);
    atomic_fetch_sub_explicit(&s->inflight, (int64_t)step, memory_order_relaxed);
    return 1;
}

static void write_drop_marker(TraceSink *s) {
    uint64_t now = atomic_load_explicit(&s->dropped, memory_order_relaxed);
    uint64_t last = atomic_load_explicit(&s->reported, memory_order_relaxed);
    if (now == last)
        return;
    atomic_store_explicit(&s->reported, now, memory_order_relaxed);
    int32_t v[3] = {(int32_t)(now - last), 0, 0};
    unsigned char rec[TRACE_REC_HDR + TRACE_RUNTIME_PAYLOAD];
    int64_t ts = mono_ns() - s->mono_ns;
    uint32_t len = sizeof v;
    uint16_t k = TR_DROP, zero = 0;
    memcpy(rec, &ts, 8);
    memcpy(rec + 8, &len, 4);
    memcpy(rec + 12, &k, 2);
    memcpy(rec + 14, &zero, 2);
    memcpy(rec + TRACE_REC_HDR, v, sizeof v);
    write_record(s, rec, sizeof rec);
}

static void wait_1ms(TraceSink *s) {
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += 1000000;
    if (until.tv_nsec >= 1000000000) {
        until.tv_nsec -= 1000000000;
        until.tv_sec++;
    }
    pthread_cond_timedwait(&s->cv, &s->mu, &until);
}

/* 把 stdio 缓冲交给 OS 页缓存——不 fsync：解码器只 read，不等介质。写者
 * 线程独占 FILE*，与 write_record 同一个 owner，无锁。 */
static void flush_buffers(TraceSink *s) {
    if (s->f)
        fflush(s->f);
    if (s->ledger)
        fflush(s->ledger);
    s->pending = 0;
}

static void drain_all(TraceSink *s) {
    int progressed;
    do {
        progressed = 0;
        for (int i = 0; i < s->nqueues; i++)
            if (s->queues[i])
                progressed |= drain_one(s, s->queues[i]);
        uint64_t before = atomic_load_explicit(&s->reported, memory_order_relaxed);
        write_drop_marker(s);
        progressed |= before != atomic_load_explicit(&s->reported, memory_order_relaxed);
        /* 只看时间门，不看本轮有没有新记录：长 burst 每 ≤100 ms 刷一次，
         * 最后一批在写者追平后门一开就落盘，不会卡在 stdio 缓冲里等下一条。
         * 没有待刷字节则零 syscall；成本与记录速率无关。 */
        if (s->pending && mono_ns() - s->last_flush_ns >= TRACE_FLUSH_NS) {
            flush_buffers(s);
            s->last_flush_ns = mono_ns();
        }
    } while (progressed);
}

static void *trace_writer(void *arg) {
    TraceSink *s = arg;
    for (;;) {
        drain_all(s);

        pthread_mutex_lock(&s->mu);
        if (atomic_load_explicit(&s->stop, memory_order_relaxed)) {
            pthread_mutex_unlock(&s->mu);
            break;
        }
        int flushing = atomic_exchange_explicit(&s->flush_req, 0, memory_order_relaxed);
        uint64_t target = atomic_load_explicit(&s->flush_seq, memory_order_relaxed);
        pthread_mutex_unlock(&s->mu);

        /* flush 标记之前发出的事件必须落盘；之后再发的属并发事件，不保证。 */
        if (flushing)
            drain_all(s);

        pthread_mutex_lock(&s->mu);
        if (flushing) {
            flush_buffers(s);
            if (s->f)
                fsync(fileno(s->f));
            if (s->ledger)
                fsync(fileno(s->ledger));
            atomic_store_explicit(&s->flush_done, target, memory_order_release);
            pthread_cond_broadcast(&s->cv);
        }
        wait_1ms(s);
        pthread_mutex_unlock(&s->mu);
    }
    return NULL;
}

/* ---- 生命周期 ---- */

void trace_init(VM *vm) {
    vm->trace_queues = NULL;
    vm->trace_queues_count = 0;
    vm->trace_sink = NULL;
}

void trace_pool_alloc(VM *vm, int count) {
    if (count <= vm->trace_queues_count)
        return;
    TraceQueue **qs = realloc(vm->trace_queues, (size_t)count * sizeof(TraceQueue *));
    if (!qs)
        return;
    for (int i = vm->trace_queues_count; i < count; i++) {
        TraceQueue *q = calloc(1, sizeof(TraceQueue));
        if (q && (q->buf = malloc(TRACE_QUEUE_CAP))) {
            q->cap = TRACE_QUEUE_CAP;
            qs[i] = q;
        } else {
            if (q)
                free(q);
            qs[i] = NULL; /* 观测设施不反过来杀死被观测程序 */
        }
    }
    vm->trace_queues = qs;
    vm->trace_queues_count = count;
}

void trace_bind(VM *vm, int idx) {
    tls_queue = (idx >= 0 && idx < vm->trace_queues_count) ? vm->trace_queues[idx] : NULL;
}

/* 关停（正常 vm_free / set_sink 替换）：join 写者、关文件、清 gate。
 * 不自动 flush —— 设计明确删掉 atexit/vm_free 兜底 dump，落盘由显式
 * trace.flush() 负责；这里只保证没有后台线程残留。 */
static void sink_stop(TraceSink *s) {
    if (s->writer_started) {
        pthread_mutex_lock(&s->mu);
        atomic_store_explicit(&s->stop, 1, memory_order_relaxed);
        pthread_cond_broadcast(&s->cv);
        pthread_mutex_unlock(&s->mu);
        pthread_join(s->writer, NULL);
        s->writer_started = 0;
    }
    if (s->f) {
        fclose(s->f);
        s->f = NULL;
    }
    if (s->ledger) {
        fclose(s->ledger);
        s->ledger = NULL;
    }
    for (int i = 0; i < s->nqueues; i++)
        if (s->queues[i])
            atomic_store_explicit(&s->queues[i]->sink, NULL, memory_order_release);
}

static void sink_free(TraceSink *s) {
    sink_stop(s);
    pthread_cond_destroy(&s->cv);
    pthread_mutex_destroy(&s->mu);
    free(s->dir);
    free(s->fname);
    free(s->ledger_name);
    free(s);
}

void trace_free(VM *vm) {
    if (vm->trace_sink) {
        sink_free(vm->trace_sink);
        vm->trace_sink = NULL;
    }
    for (int i = 0; i < vm->trace_queues_count; i++) {
        if (vm->trace_queues[i]) {
            free(vm->trace_queues[i]->buf);
            free(vm->trace_queues[i]);
        }
    }
    free(vm->trace_queues);
    vm->trace_queues = NULL;
    vm->trace_queues_count = 0;
    tls_queue = NULL;
}

/* ---- 薄入口：既有 cfunc 的肉身（§5.2）----
 * 内省服务线程两样东西都没有 —— 没有 Proc（值在堆上要它才能分配）、没有
 * 堆上的 HeapString（参数是 TA 值）⇒ 把「建 sink / 拨组 / 看状态」退化成
 * 只吃 C 字符串与位掩码的入口，既有 cfunc 变成薄封装。 */

int trace_sink_start(VM *vm, const char *dir, int count, int64_t size) {
    if (!dir || !*dir)
        return TRACE_SINK_ERR;
    if (count <= 0)
        count = TRACE_DEFAULT_COUNT;
    if (size <= 0)
        size = TRACE_DEFAULT_SIZE;
    if (count > 1024 || size > ((int64_t)1 << 30) ||
        size < TRACE_HEADER + TRACE_REC_HDR + TRACE_RUNTIME_PAYLOAD)
        return TRACE_SINK_ERR;
    if (mkdir(dir, 0777) != 0 && errno != EEXIST)
        return TRACE_SINK_ERR;
    if (!vm->trace_queues_count)
        return TRACE_SINK_ERR; /* vm_run 还没建 worker 队列 */

    if (vm->trace_sink)
        return TRACE_SINK_EXISTS; /* 一进程一次：替换 sink 与无锁 emit 无法安全并发 */

    TraceSink *s = calloc(1, sizeof(TraceSink));
    if (!s)
        return TRACE_SINK_ERR;
    s->dir = strdup(dir);
    if (!s->dir) {
        free(s);
        return TRACE_SINK_ERR;
    }
    size_t ledger_len = strlen(s->dir) + sizeof TRACE_LEDGER_NAME + 2;
    s->ledger_name = malloc(ledger_len);
    if (!s->ledger_name) {
        sink_free(s);
        return TRACE_SINK_ERR;
    }
    snprintf(s->ledger_name, ledger_len, "%s/%s", s->dir, TRACE_LEDGER_NAME);
    unlink(s->ledger_name);
    s->ledger = fopen(s->ledger_name, "ab");
    if (!s->ledger) {
        sink_free(s);
        return TRACE_SINK_ERR;
    }
    s->epoch_ns = real_ns();
    s->mono_ns = mono_ns();
    write_header(s->ledger, s->epoch_ns, s->mono_ns, 0);
    fflush(s->ledger); /* 同上：空 ledger 也是一份合法文件 */
    s->count = count;
    s->file_size = (uint64_t)size;
    s->budget = count * size;
    int64_t room = (int64_t)s->file_size - TRACE_HEADER - TRACE_REC_HDR;
    s->max_payload =
        room < TRACE_QUEUE_CAP - TRACE_REC_HDR ? (uint32_t)room : TRACE_QUEUE_CAP - TRACE_REC_HDR;
    s->queues = vm->trace_queues;
    s->nqueues = vm->trace_queues_count;
    pthread_mutex_init(&s->mu, NULL);
    pthread_cond_init(&s->cv, NULL);
    rotate_file(s);
    if (!s->f) {
        sink_free(s);
        return TRACE_SINK_ERR;
    }
    for (int i = 0; i < s->nqueues; i++)
        if (s->queues[i])
            atomic_store_explicit(&s->queues[i]->sink, s, memory_order_release);
    if (pthread_create(&s->writer, NULL, trace_writer, s) != 0) {
        sink_free(s);
        return TRACE_SINK_ERR;
    }
    s->writer_started = 1;
    vm->trace_sink = s;
    return TRACE_SINK_OK;
}

int trace_groups_set(VM *vm, unsigned mask, int on) {
    TraceSink *s = vm->trace_sink;
    if (!s)
        return -1; /* 没有 sink：无从拨 */
    if (on)
        atomic_fetch_or_explicit(&s->groups, mask, memory_order_relaxed);
    else
        atomic_fetch_and_explicit(&s->groups, ~mask, memory_order_relaxed);
    return 0;
}

/* 「设成这几组」= 一条 store：并发读者任何时刻看到的都是旧值或新值，不会
 * 经过「全关」瞬态（「先清全组再置位」的两步 RMW 就会）。只有 trace_set_fn
 * 一个消费者，所以留在本编译单元。 */
static int trace_groups_store(VM *vm, unsigned groups) {
    TraceSink *s = vm->trace_sink;
    if (!s)
        return -1; /* 没有 sink：无从拨 */
    atomic_store_explicit(&s->groups, groups, memory_order_relaxed);
    return 0;
}

int trace_status_get(VM *vm, TraceStatus *out) {
    TraceSink *s = vm->trace_sink;
    if (!s)
        return 0;
    memset(out, 0, sizeof *out);
    snprintf(out->dir, sizeof out->dir, "%s", s->dir);
    out->groups = atomic_load_explicit(&s->groups, memory_order_relaxed);
    out->dropped = atomic_load_explicit(&s->dropped, memory_order_relaxed);
    out->bytes = atomic_load_explicit(&s->file_bytes, memory_order_relaxed);
    return 1;
}

/* ---- TA→C external fn（静态宿主模块 trace）---- */

int trace_group_lookup(const char *name, unsigned *mask) {
    if (!strcmp(name, "all")) {
        *mask = TRACE_GROUP_ALL;
        return 1;
    }
    if (!strcmp(name, "sched")) {
        *mask = TRACE_GROUP_SCHED;
        return 1;
    }
    if (!strcmp(name, "gc")) {
        *mask = TRACE_GROUP_GC;
        return 1;
    }
    return 0; /* 业务事件名 / 未知名字：词表之外的都不认得 */
}

static Val trace_set_sink_fn(VM *vm, Proc *p, Val *args, int nargs) {
    (void)p;
    (void)nargs;
    if (!val_is_string(args[0]) || !val_is_int(args[1]) || !val_is_int(args[2]))
        return val_int(-1);
    HeapString *path = val_get_string(args[0]);
    int rc = trace_sink_start(vm, path->data, (int)val_get_int(args[1]), val_get_int(args[2]));
    return val_int(rc == TRACE_SINK_OK ? 0 : -1);
}

static Val trace_enable_fn(VM *vm, Proc *p, Val *args, int nargs) {
    (void)p;
    (void)nargs;
    if (!val_is_string(args[0]))
        return val_int(-1);
    HeapString *sel = val_get_string(args[0]);
    char name[32];
    if (sel->len >= (int)sizeof name)
        return val_int(0);
    memcpy(name, sel->data, (size_t)sel->len);
    name[sel->len] = 0;
    unsigned bit = 0;
    if (!trace_group_lookup(name, &bit))
        return val_int(0); /* 业务名：TA 侧 gate，不是 C 的错 */
    return val_int(trace_groups_set(vm, bit, 1) == 0 ? 0 : -1);
}

static Val trace_disable_fn(VM *vm, Proc *p, Val *args, int nargs) {
    (void)p;
    (void)nargs;
    if (!val_is_string(args[0]))
        return val_int(-1);
    HeapString *sel = val_get_string(args[0]);
    char name[32];
    if (sel->len >= (int)sizeof name)
        return val_int(0);
    memcpy(name, sel->data, (size_t)sel->len);
    name[sel->len] = 0;
    unsigned bit = 0;
    if (!trace_group_lookup(name, &bit))
        return val_int(0);
    return val_int(trace_groups_set(vm, bit, 0) == 0 ? 0 : -1);
}

static Val trace_set_fn(VM *vm, Proc *p, Val *args, int nargs) {
    (void)p;
    (void)nargs;
    unsigned groups = 0;
    Val selectors = args[0];
    while (val_is_pair(selectors)) {
        Val one = val_get_car(selectors);
        if (val_is_string(one)) {
            HeapString *sel = val_get_string(one);
            char name[32];
            if (sel->len < (int)sizeof name) {
                memcpy(name, sel->data, (size_t)sel->len);
                name[sel->len] = 0;
                unsigned bit = 0;
                if (trace_group_lookup(name, &bit))
                    groups |= bit;
            }
        }
        selectors = val_get_cdr(selectors);
    }
    /* 「设成这几组」不是「再开这几组」：整字一次写（空表/全未知名那种输入
     * 同样把组清空）。没有 sink 时返回 -1。 */
    return val_int(trace_groups_store(vm, groups) == 0 ? 0 : -1);
}

static Val trace_is_enabled_fn(VM *vm, Proc *p, Val *args, int nargs) {
    (void)p;
    (void)nargs;
    if (!val_is_string(args[0]) || !vm->trace_sink)
        return val_false();
    HeapString *sel = val_get_string(args[0]);
    char name[32];
    if (sel->len >= (int)sizeof name)
        return val_false();
    memcpy(name, sel->data, (size_t)sel->len);
    name[sel->len] = 0;
    unsigned bit = 0;
    if (!trace_group_lookup(name, &bit))
        return val_false();
    unsigned groups = atomic_load_explicit(&vm->trace_sink->groups, memory_order_relaxed);
    return (groups & bit) == bit ? val_true() : val_false();
}

static Val trace_dropped_fn(VM *vm, Proc *p, Val *args, int nargs) {
    (void)p;
    (void)args;
    (void)nargs;
    TraceSink *s = vm->trace_sink;
    return val_int(s ? (int64_t)atomic_load_explicit(&s->dropped, memory_order_relaxed) : 0);
}

static Val trace_emit_fn(VM *vm, Proc *p, Val *args, int nargs) {
    (void)vm;
    (void)p;
    (void)nargs;
    if (!val_is_string(args[0]))
        return val_int(-1);
    HeapString *payload = val_get_string(args[0]);
    /* 超限由 enqueue 统一丢弃并计入 dropped()，这里不另设门槛。 */
    emit_rec(TR_BIZ, payload->data, (uint32_t)payload->len, 0);
    return val_int(0);
}

static Val trace_span_fn(VM *vm, Proc *p, Val *args, int nargs) {
    (void)vm;
    (void)p;
    (void)nargs;
    if (!val_is_string(args[0]))
        return val_int(-1);
    HeapString *payload = val_get_string(args[0]);
    emit_rec(TR_SPAN, payload->data, (uint32_t)payload->len, 0);
    return val_int(0);
}

static Val trace_flush_fn(VM *vm, Proc *p, Val *args, int nargs) {
    (void)p;
    (void)args;
    (void)nargs;
    TraceSink *s = vm->trace_sink;
    if (!s || !s->writer_started)
        return val_int(-1);
    pthread_mutex_lock(&s->mu);
    uint64_t seq = atomic_fetch_add_explicit(&s->flush_seq, 1, memory_order_relaxed) + 1;
    atomic_store_explicit(&s->flush_req, 1, memory_order_relaxed);
    pthread_cond_broadcast(&s->cv);

    while (atomic_load_explicit(&s->flush_done, memory_order_acquire) < seq)
        pthread_cond_wait(&s->cv, &s->mu);
    pthread_mutex_unlock(&s->mu);
    return val_int(0);
}

static TaFunc trace_funcs[] = {{"set_sink", trace_set_sink_fn, 3},
                               {"enable", trace_enable_fn, 1},
                               {"disable", trace_disable_fn, 1},
                               {"set", trace_set_fn, 1},
                               {"is_enabled", trace_is_enabled_fn, 1},
                               {"dropped", trace_dropped_fn, 0},
                               {"emit", trace_emit_fn, 1},
                               {"span", trace_span_fn, 1},
                               {"flush", trace_flush_fn, 0},
                               {NULL, NULL, 0}};

void vm_register_trace_module(VM *vm) { vm_register_module(vm, "trace", trace_funcs, 9); }