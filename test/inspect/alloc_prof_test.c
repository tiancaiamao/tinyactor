/* 分配采样（§5.8.1）的 C 层直证：跳档公式、字节权重、depth<=0 丢弃、
 * trylock 抢不到就丢样本、TLS 为空不采样。
 *
 * 为什么只能在 C 层摆：字节权重这一版没有出口（alloc-<n>.json 的 unit/
 * weight 参数化归 P2-T4b），TA 侧看不到 total_bytes；而「手拿着 ps->lock 的
 * 时候去分配」「没在跑 proc 的线程里分配」「walker 回 depth 0」这三件事在 TA
 * 程序里造不出来。所以这里直接驱动 ta_inline.h 里那唯一一处 arena bump。
 *
 * 夹具：最小 VM + 一个 Proc + 4 MiB arena，gc_trigger 抬到天上 —— 一次 GC
 * 都不许发生：GC 把 heap_ptr 压回 live 会让同一段地址被重复计入（§5.8.1 的
 * alloc_space 口径），那样 total_bytes 就与真实分配量对不上，档位公式也测不
 * 准。图像没装载 ⇒ vm->walk_stack 是 NULL，栈形状由测试装一个假 walker 给定
 * （frames[0] = 叶帧，与 lisp_walk_stack 同序）。
 *
 * Build（仓库根，目标由 Makefile 按当前变体建；run_inspect_tests.sh 只负责跑）:
 *   make build/alloc_prof_test$(MOD_SUFFIX)      # MOD_SUFFIX 空 / _asan / _tsan / _cov
 *
 * Expect: exit 0 + "alloc-prof ok"（任一判据不符 → exit 1 + 明细）。
 */
#include "ta.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_bad = 0;

static void check(const char *what, long long got, long long want) {
    if (got != want) {
        printf("FAIL %s: got %lld want %lld\n", what, got, want);
        g_bad++;
    }
}

/* ---- ProfState / ProfEntry 的镜像 --------------------------------------
 * 两个结构体是 prof.c 私有的，这一版又没有快照出口（prof_snapshot_take 归
 * P2-T4b），所以只能按字段顺序抄一份来读两个总量与表项。**改 src/prof.c 的
 * typedef 必须同步改这里**（下面 mirror.out_base 那条断言就是错位的哨兵）。 */
typedef struct {
    int *frames;
    int depth;
    uint64_t weight_ns;
    uint64_t samples;
    uint64_t weight_bytes;
    uint64_t samples_alloc;
} TProfEntry;

typedef struct {
    uint64_t hash;
    int entry;
} TProfSlot;

typedef struct {
    pthread_mutex_t lock;
    TProfEntry *entries;
    int entry_count, entry_cap;
    TProfSlot *slots;
    int slot_cap, slot_used;
    char *out_base;
    uint64_t total_ns;
    uint64_t total_samples;
    uint64_t total_bytes;
    uint64_t total_alloc_samples;
    uint64_t wall_start_ns;
    int dump_seq;
} TProfState;

/* 假 walker：回 g_depth 帧（0 = 「未建帧的 proc / spawn 时父线程往子 arena
 * 的深拷」那种情形）。fid 从 1 起、无名字 —— writer 的 fn#<id> 兜底。 */
static int g_depth = 2;

static int fake_walk(const VM *vm, const Proc *p, int *out, int max_depth) {
    (void)vm;
    (void)p;
    int n = g_depth < max_depth ? g_depth : max_depth;
    for (int i = 0; i < n; i++)
        out[i] = i + 1;
    return n;
}

/* 档位公式的独立换算（不调被测代码，避免「拿实现验实现」）：shift 固定 12，
 * 一次分配（一次 bump）跨过 >= 1 个 4 KiB 档就记**一个**样本，权重 = 跨过的
 * 档数 << 12；没跨档不记。§5.8.1 的样本口径就是「一个 bump 一个样本」，大对象
 * 跳多档也是 1 个（权重才按档数放大，§7-20）。 */
static void bump_expect(Proc *p, int size, long long *bytes, long long *samples) {
    int h0 = p->heap_ptr;
    proc_heap_alloc(p, size);
    int h1 = p->heap_ptr;
    long long bands = ((long long)(h1 >> 12) - (long long)(h0 >> 12));
    if (bands > 0) {
        *bytes += bands << 12;
        *samples += 1;
    }
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0); /* 管道下 stdout 默认全缓冲：崩溃时断言会丢 */
    VM *vm = vm_new();
    if (vm == NULL) {
        printf("FAIL vm_new\n");
        return 1;
    }
    Proc *p = proc_new(vm);
    uint8_t *mem = calloc(1, 1 << 22); /* 4 MiB：够装 ~500 KiB 分配而不触 fit 检查 */
    if (mem == NULL)
        return 1;
    proc_set_mem(p, mem, 1 << 22);
    p->gc_trigger = 1 << 30; /* 本测试一次都不 GC（见文件头） */
    vm->walk_stack = fake_walk;

    char base[512];
    const char *tmp = getenv("TMPDIR");
    snprintf(base, sizeof base, "%s/alloc_prof_test_%d", (tmp && *tmp) ? tmp : "/tmp",
             (int)getpid());
    prof_init(vm, base);
    TProfState *ps = (TProfState *)(void *)atomic_load(&vm->prof);
    if (ps == NULL) {
        printf("FAIL prof_init\n");
        return 1;
    }
    /* 镜像结构错位哨兵：out_base 必须还是上面传进去的那个串。 */
    check("mirror.out_base", ps->out_base != NULL && strcmp(ps->out_base, base) == 0, 1);

    /* ---- (e) 不在跑 proc 的线程（TLS 未置位）：一个样本也不记 -----------
     * 档位已经开着了（shift=12）⇒ 唯一的门就是 TLS 本身。 */
    atomic_store(&vm->alloc_prof_shift, 12);
    ta_tls_vm = NULL;
    check("gate.tls_off", ta_alloc_prof_on(), 0);
    alloc_prof_bump(p, 0, 1 << 16); /* 直接调也不许有副作用 */
    proc_heap_alloc(p, 1 << 16);    /* 走 bump 钩子也一样 */
    check("tls_off.total_bytes", (long long)ps->total_bytes, 0);
    check("tls_off.total_samples", (long long)ps->total_alloc_samples, 0);
    check("tls_off.entries", ps->entry_count, 0);

    /* ---- (a) 档位关着（shift == 0）：钩子一次都不该进 ---------------- */
    ta_tls_vm = vm;
    atomic_store(&vm->alloc_prof_shift, 0);
    check("gate.shift0", ta_alloc_prof_on(), 0);
    const int heap_at_off = p->heap_ptr;
    for (int i = 0; i < 128; i++)
        proc_heap_alloc(p, 1024); /* 128 KiB */
    check("shift0.heap_grew", p->heap_ptr - heap_at_off, 128 * 1024);
    check("shift0.total_bytes", (long long)ps->total_bytes, 0);
    check("shift0.total_samples", (long long)ps->total_alloc_samples, 0);
    check("shift0.entries", ps->entry_count, 0);

    /* ---- (b) shift = 12：跳档公式、字节权重、样本数 ------------------- */
    atomic_store(&vm->alloc_prof_shift, 12);
    check("gate.shift12", ta_alloc_prof_on(), 1);
    const int h0 = p->heap_ptr;
    long long want_bytes = 0, want_samples = 0;
    for (int i = 0; i < 6; i++)
        bump_expect(p, 1024 * (i + 1), &want_bytes, &want_samples); /* 21 KiB，逐步跨档 */
    bump_expect(p, 20000, &want_bytes, &want_samples); /* 一个大对象跨多档（§7-20） */
    for (int i = 0; i < 100; i++)
        bump_expect(p, 1024, &want_bytes, &want_samples); /* 100 KiB */
    const int h1 = p->heap_ptr;
    const long long allocated = (long long)h1 - h0;
    check("b.allocated_ge_100k", allocated >= 100 * 1024, 1);
    check("b.bands_ge_1", want_samples > 0, 1);
    check("b.total_bytes", (long long)ps->total_bytes, want_bytes);
    check("b.total_alloc_samples", (long long)ps->total_alloc_samples, want_samples);
    /* 验收口径：与真实分配量之差不到一个档（2 个端点各自舍掉 < 1 档）。 */
    check("b.bytes_near_allocated", llabs((long long)ps->total_bytes - allocated) < 4096, 1);
    check("b.bytes_within_2_bands", llabs((long long)ps->total_bytes - allocated) < 2 * 4096, 1);
    /* 样本落在 depth >= 1 的表项上：一条栈一个表项。表项可能一个都没有
     * （样本全丢）⇒ 空指针要给断言红，不是段错误。 */
    check("b.entry_count", ps->entry_count, 1);
    const TProfEntry *e0 = ps->entry_count > 0 ? &ps->entries[0] : NULL;
    check("b.entry_depth", e0 != NULL ? e0->depth : -1, 2);
    check("b.entry_weight_bytes", e0 != NULL ? (long long)e0->weight_bytes : -1, want_bytes);
    check("b.entry_samples_alloc", e0 != NULL ? (long long)e0->samples_alloc : -1, want_samples);

    /* ---- 换一条栈（depth = 1）：新表项，两条栈各记各的 ---------------- */
    g_depth = 1;
    long long w2 = 0, s2 = 0;
    for (int i = 0; i < 64; i++)
        bump_expect(p, 1024, &w2, &s2); /* 64 KiB */
    const int h3 = p->heap_ptr;
    check("stacks.entry_count", ps->entry_count, 2);
    long long sum_bytes = 0, sum_samples = 0;
    int depth_ok = 1, per_stack_ok = 0;
    for (int i = 0; i < ps->entry_count; i++) {
        const TProfEntry *e = &ps->entries[i];
        if (e->depth < 1)
            depth_ok = 0;
        sum_bytes += (long long)e->weight_bytes;
        sum_samples += (long long)e->samples_alloc;
        if (e->depth == 2 && (long long)e->weight_bytes == want_bytes)
            per_stack_ok++;
        if (e->depth == 1 && (long long)e->weight_bytes == w2)
            per_stack_ok++;
    }
    check("stacks.depth_ge_1", depth_ok, 1);
    check("stacks.sum_bytes", sum_bytes, (long long)ps->total_bytes);
    check("stacks.sum_samples", sum_samples, (long long)ps->total_alloc_samples);
    check("stacks.per_stack_weights", per_stack_ok, 2);
    check("stacks.total_bytes", (long long)ps->total_bytes, want_bytes + w2);
    check("stacks.total_samples", (long long)ps->total_alloc_samples, want_samples + s2);

    /* ---- (c) depth <= 0：丢弃不记账（不许凭空多一个空栈档位） ---------- */
    g_depth = 0;
    long long tb = (long long)ps->total_bytes;
    long long ts = (long long)ps->total_alloc_samples;
    int ec = ps->entry_count;
    for (int i = 0; i < 128; i++)
        proc_heap_alloc(p, 1024);                   /* 128 KiB = 32 档 */
    check("depth0.heap_grew", p->heap_ptr > h3, 1); /* 分配本身照常发生 */
    check("depth0.total_bytes", (long long)ps->total_bytes, tb);
    check("depth0.total_samples", (long long)ps->total_alloc_samples, ts);
    check("depth0.entries", ps->entry_count, ec);

    /* ---- (d) 表被别人拿着：必须立刻返回，丢样本不记账 ---------------- */
    g_depth = 2;
    tb = (long long)ps->total_bytes;
    ts = (long long)ps->total_alloc_samples;
    ec = ps->entry_count;
    pthread_mutex_lock(&ps->lock); /* 本线程持锁：换成 pthread_mutex_lock 即自锁 */
    for (int i = 0; i < 64; i++)
        proc_heap_alloc(p, 1024); /* 64 KiB = 16 档 */
    pthread_mutex_unlock(&ps->lock);
    check("busy.total_bytes", (long long)ps->total_bytes, tb);
    check("busy.total_samples", (long long)ps->total_alloc_samples, ts);
    check("busy.entries", ps->entry_count, ec);
    /* 放开之后同一条栈照旧能记账（trylock 成功那半边）。 */
    for (int i = 0; i < 64; i++)
        proc_heap_alloc(p, 1024);
    check("free.total_bytes_gt", (long long)ps->total_bytes > tb, 1);
    check("free.entries", ps->entry_count, ec);

    /* ---- prof_collect_bytes：外部给字节的入口（同一份核心）------------ */
    tb = (long long)ps->total_bytes;
    ts = (long long)ps->total_alloc_samples;
    prof_collect_bytes(vm, p, 4096);
    check("collect_bytes.bytes", (long long)ps->total_bytes, tb + 4096);
    check("collect_bytes.samples", (long long)ps->total_alloc_samples, ts + 1);
    prof_collect_bytes(vm, p, 0); /* 非正数 = 不记 */
    prof_collect_bytes(vm, p, -1);
    check("collect_bytes.nonpos", (long long)ps->total_bytes, tb + 4096);
    check("collect_bytes.nonpos_samples", (long long)ps->total_alloc_samples, ts + 1);

    /* 收场：prof_finish 摘表 + 写两份报告（alloc 侧的输出归 P2-T4b，本测试
     * 不校验内容），写完把临时文件删掉 —— 两个文件都在 TMPDIR 下。 */
    prof_finish(vm);
    char path[560];
    snprintf(path, sizeof path, "%s.json", base);
    remove(path);
    snprintf(path, sizeof path, "%s.folded", base);
    remove(path);
    /* 不调 vm_free：它会走 resource_release_space 扫这块手造 arena（里面是
     * proc_heap_alloc 出来的裸零字节，没有 HeapHeader）⇒ ta_unknown_heap_shape。
     * walk_dirty_test.c 同样只 free 自己的 arena，余下的进程退出还给 OS。 */
    free(mem);

    if (g_bad == 0)
        printf("alloc-prof ok\n");
    return g_bad == 0 ? 0 : 1;
}