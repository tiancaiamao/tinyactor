/* P2-T4b 的输出半边（§5.6 拆快照 / §5.8.1「一个渲染器」）C 层直证：
 *
 *   (a) prof_dump_kinds 一轮（= 一次 take）写出 prof-<n>.* + alloc-<n>.*
 *       （同一个 n）**并**渲染 top；CPU 的 unit 是 "microseconds"、分配的是
 *       "none"，**期间 stderr 为空**；只带 PROF_ALLOC 时只写 alloc-<n>.* 两个
 *       文件。每轮恰好占一个 n：1,2,3,4,5 连着走，既不跳号也不烧号。
 *   (b) 文件可解析：json 括号成对、samples/weights/endValue 是期望值；folded
 *       每行 "a;b;c 权重"，且 frames[0] 是叶帧 ⇒ 输出里叶帧在**最后**。
 *   (c) top 与文件同一份快照（契约 4）：分母就是同一轮 prof-<n>.json 的
 *       endValue（3000/4000 = 75.0），CPU 3:1 ⇒ 75.0/25.0，分配另有自己的
 *       分母；权重为 0 的条目一律不进 top（两者共用一行表项，但 top 要裁）。
 *   (d) inspect_armed ⇒ prof_finish 零 stderr、零文件；inspect_armed == 0 时
 *       照旧写文件 + 打摘要；prof_finish 幂等（第二次调用什么都不做）。
 *   (f) 目录不可写：一个文件都写不出（返回 0 = 没写成任何一张），但 top 照样
 *       从那一份快照出、一行 stderr 都不打、n 照样占一个（不跳号）。
 *   (g) 零权重条目：只攒过分配的栈在 CPU 侧权重为 0 —— CPU 一条都不列、
 *       分母为 0 不除零（CPU 图 endValue 0 照写）。
 *   (e) 锁窗口：prof_snapshot_take 之后 ps->lock 必须是开的（写盘/渲染全在
 *       锁外），且上面那条「锁开着」的判据拿的是真锁（镜像哨兵）。
 *   (h) dump_seq 的 ++ 必须在 ps->lock 内：持有那把锁的线程看见的号不许变，
 *       并发 take 拿到的号不许重复。
 *
 * 为什么只能在 C 层摆：writer 吃的是 ProfSnapshot 与 ProfUnit（prof.c 私有），
 * 「take 之后锁是开的」「stderr 必须是空的」「inspect 会话终局不许落文件」这三件
 * 在 TA 程序里都造不出来（inspect 的 prof.start/dump/stop 归 P2-T5）。
 *
 * 夹具：最小 VM + 一个 Proc + 假 walker（栈形状由测试给）+ 一张 fn_names 表
 * （名字可读，且让 prof_print_summary 的 top 有行可打）。采样走公开入口
 * prof_collect / prof_collect_bytes —— 表是自己攒的，不去碰 ProfState 的私有
 * 字段（唯一例外：借 ps->lock 判锁窗口，(h) 要看 dump_seq 就得把前面的字段摆
 * 全，见 TProfStateHead）。
 *
 * Build（仓库根，目标由 Makefile 按当前变体建；run_inspect_tests.sh 只负责跑）:
 *   make build/prof_dump_test$(MOD_SUFFIX)      # MOD_SUFFIX 空 / _asan / _tsan / _cov
 *
 * Expect: exit 0 + "prof-dump ok"（任一判据不符 → exit 1 + 明细）。
 */
#include "ta.h"
#include <dirent.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_bad = 0;

static void check(const char *what, long long got, long long want) {
    if (got != want) {
        printf("FAIL %s: got %lld want %lld\n", what, got, want);
        g_bad++;
    }
}

static void check_str(const char *what, const char *hay, const char *needle) {
    if (hay == NULL || strstr(hay, needle) == NULL) {
        printf("FAIL %s: missing [%s] in [%s]\n", what, needle, hay ? hay : "(null)");
        g_bad++;
    }
}

static void check_no_str(const char *what, const char *hay, const char *needle) {
    if (hay != NULL && strstr(hay, needle) != NULL) {
        printf("FAIL %s: unexpected [%s]\n", what, needle);
        g_bad++;
    }
}

/* ---- 假 walker：frames[0] = 叶帧（与 lisp_walk_stack 同序）-------------- */
static int g_depth = 3;
static int g_frames[4] = {2, 1, 0, 0};

static void set_stack(int depth, int f0) {
    g_depth = depth;
    g_frames[0] = f0;
}

static int fake_walk(const VM *vm, const Proc *p, int *out, int max_depth) {
    (void)vm;
    (void)p;
    int n = g_depth < max_depth ? g_depth : max_depth;
    for (int i = 0; i < n; i++)
        out[i] = g_frames[i];
    return n;
}

/* ---- 文件与 stderr 的小工具 -------------------------------------------- */
static char *slurp(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long n = ftell(f);
    if (n < 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    char *buf = malloc((size_t)n + 1);
    if (buf == NULL) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)n, f);
    buf[got] = '\0';
    fclose(f);
    return buf;
}

static int file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

/* 目录里非 "."/".." 的项数（判「有没有多出文件」）。 */
static int count_files(const char *dir) {
    DIR *d = opendir(dir);
    if (d == NULL)
        return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0)
            n++;
    }
    closedir(d);
    return n;
}

/* 收场：把一个目录里的文件逐个 unlink 再 rmdir（不为测试在 TMPDIR 里留垃圾）。 */
static void rm_tree(const char *dir) {
    DIR *d = opendir(dir);
    if (d == NULL)
        return;
    char path[1024];
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        unlink(path);
    }
    closedir(d);
    rmdir(dir);
}

static int g_err_saved = -1;
static const char *g_err_path = NULL;

/* 把 stderr 接到 path 上（prof.c 的 stderr 出口只有 fprintf(stderr, …)，
 * 于是「一行都不许打」可以按字节数判）。 */
static void stderr_begin(const char *path) {
    fflush(stderr);
    g_err_path = path;
    g_err_saved = dup(fileno(stderr));
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        g_err_saved = -1;
        return;
    }
    dup2(fd, fileno(stderr));
    close(fd);
}

/* 停止捕获，返回捕到的字节数；-1 = 捕获没开起来。 */
static long stderr_end(void) {
    fflush(stderr);
    long n = -1;
    if (g_err_saved >= 0) {
        dup2(g_err_saved, fileno(stderr));
        close(g_err_saved);
        g_err_saved = -1;
        struct stat st;
        if (g_err_path != NULL && stat(g_err_path, &st) == 0)
            n = (long)st.st_size;
    }
    return n;
}

/* 最简 JSON 结构校验（不依赖 python）：括号/方括号成对，字符串内的不算。
 * 输出里的名字（main/outer/leaf）不带括号，所以跳过引号段就够。 */
static int json_balanced(const char *s) {
    int depth = 0, in_str = 0;
    if (s == NULL)
        return 0;
    for (; *s; s++) {
        if (in_str) {
            if (*s == '\\' && s[1] != '\0') {
                s++;
                continue;
            }
            if (*s == '"')
                in_str = 0;
            continue;
        }
        if (*s == '"')
            in_str = 1;
        else if (*s == '{' || *s == '[')
            depth++;
        else if (*s == '}' || *s == ']') {
            if (--depth < 0)
                return 0;
        }
    }
    return depth == 0 && in_str == 0;
}

/* ProfState 从头到 dump_seq 的一份镜像：镜像把前面的字段都摆全了，是为了
 * (h) 能读 dump_seq（它没有出口，本任务也不往 ta.h 加）。
 * 前三个判据只借第一个字段 ps->lock：拿它判「take 出锁之后锁是开的」，错位的话
 * 下面的 e.mirror_* 哨兵会红（拿的要是假锁，e.lock_free_after_take 就成了废话）。
 * **改 src/prof.c 的 ProfState 字段顺序必须同步改这里。** */
typedef struct {
    pthread_mutex_t lock;
    void *entries;
    int entry_count, entry_cap;
    void *slots;
    int slot_cap, slot_used;
    char *out_base;
    uint64_t total_ns;
    uint64_t total_samples;
    uint64_t total_bytes;
    uint64_t total_alloc_samples;
    uint64_t wall_start_ns;
    int dump_seq;
} TProfStateHead;

/* 取一份快照读总量（顺带用掉一个 dump_seq —— 这只影响 seq 断言的位置）。 */
static uint64_t snap_total_bytes(VM *vm) {
    struct ProfState *ps = atomic_load(&vm->prof);
    if (ps == NULL)
        return 0;
    ProfSnapshot snap;
    if (!prof_snapshot_take(ps, &snap, NULL))
        return 0;
    uint64_t b = snap.total_bytes;
    prof_snapshot_free(&snap);
    return b;
}

/* ---- (h) 的探针：dump_seq 的 ++ 到底在不在 ps->lock 里 ------------------
 * 几个取者线程拼命 prof_snapshot_take、一个观察者占着锁读两遍 dump_seq。
 * 正确实现（++ 在临界区里、被那把锁串起来）下两条判据恒真：
 *   观察者：持锁期间没人能进临界区 ⇒ 号不许变；
 *   取者：一次 take 一个号、且 ++ 被锁串行化 ⇒ 号不许重复。
 * ++ 一挪出锁，两条都变成竞态（号在锁外等着写、读-改-写也不再串行）。
 *
 * 取者数 = 4：++ 挪出锁之后，「解锁 → 递增」这个几纳秒的窗口要在两个取者之间
 * 重叠才现形（另外读-改-写也不再串行），人越多越容易撞上。实测（树外副本，
 * 变异 = 把 ++ 提到 unlock 之后）：4 取者 × 20000 take 连跑 10 趟全红
 * （h.no_dup_seq 报 51–450，正常树 0）；2 取者同样跑量只是偶发红。 */
typedef struct {
    struct ProfState *ps;
    TProfStateHead *head;
    int takes;  /* 每个取者跑多少次 */
    int rounds; /* 观察者最多抢多少次锁 */
} SeqProbe;

#define PROBE_TAKERS 4
#define PROBE_SEQ_MAX (1 << 20) /* 号 → 出现过；跑量远小于这个数 */

static _Atomic int g_probe_takers_done;
static _Atomic long g_probe_takes;
static _Atomic long g_probe_rounds;
static _Atomic long g_probe_bad_lock; /* 持锁期间 dump_seq 变过 */
static _Atomic long g_probe_dup;      /* 两个 take 拿到同一个号 */
static _Atomic int g_seq_seen[PROBE_SEQ_MAX];

static void *probe_taker(void *arg) {
    SeqProbe *pr = arg;
    for (int i = 0; i < pr->takes; i++) {
        ProfSnapshot snap;
        uint64_t seq = 0;
        if (!prof_snapshot_take(pr->ps, &snap, &seq)) {
            atomic_fetch_add(&g_probe_dup, 1); /* take 不该失败：算红 */
            continue;
        }
        prof_snapshot_free(&snap);
        if (seq < PROBE_SEQ_MAX && atomic_fetch_add(&g_seq_seen[seq], 1) != 0)
            atomic_fetch_add(&g_probe_dup, 1);
        atomic_fetch_add(&g_probe_takes, 1);
    }
    atomic_fetch_add(&g_probe_takers_done, 1);
    return NULL;
}

static void *probe_observer(void *arg) {
    SeqProbe *pr = arg;
    for (int i = 0; i < pr->rounds; i++) {
        /* trylock 忙等：锁一松就钻进去（比 lock 的 futex 唤醒快得多）。 */
        int spins = 0;
        while (pthread_mutex_trylock(&pr->head->lock) != 0) {
            if (atomic_load(&g_probe_takers_done) >= PROBE_TAKERS)
                return NULL; /* 取者都跑完了，不用再抢 */
            if (++spins % 64 == 0)
                sched_yield();
        }
        int d0 = pr->head->dump_seq;
        for (volatile int k = 0; k < 256; k++) {
            /* 持锁空转一会儿：号要是在锁外等着写，它就落在这段里。 */
        }
        int d1 = pr->head->dump_seq;
        pthread_mutex_unlock(&pr->head->lock);
        if (d0 != d1)
            atomic_fetch_add(&g_probe_bad_lock, 1);
        atomic_fetch_add(&g_probe_rounds, 1);
    }
    return NULL;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0); /* 管道下 stdout 默认全缓冲：崩溃时断言会丢 */
    VM *vm = vm_new();
    if (vm == NULL) {
        printf("FAIL vm_new\n");
        return 1;
    }
    /* fid → 名字：0 = main（根）、1 = outer、2 = leaf（叶）。真实跑法里这张表
     * 由 tavm 装载 .tabc 时填；这里直接给，prof 侧只认 vm_fn_name。 */
    static char *names[] = {(char *)"main", (char *)"outer", (char *)"leaf"};
    vm->fn_names = names;
    vm->fn_names_count = 3;
    vm->fn_names_cap = 3;
    vm->fn_count = 3;

    Proc *p = proc_new(vm);
    uint8_t *mem = calloc(1, 1 << 20);
    if (mem == NULL)
        return 1;
    proc_set_mem(p, mem, 1 << 20);
    p->gc_trigger = 1 << 30; /* 本测试不做 arena 分配，只借 p->mem 非空 */
    vm->walk_stack = fake_walk;

    const char *tmp = getenv("TMPDIR");
    char work[600];
    snprintf(work, sizeof work, "%s/prof_dump_test_%d_XXXXXX", (tmp && *tmp) ? tmp : "/tmp",
             (int)getpid());
    if (mkdtemp(work) == NULL) {
        printf("FAIL mkdtemp\n");
        return 1;
    }
    char dirA[640], dirB[640], errlog[640], base[640];
    snprintf(dirA, sizeof dirA, "%s/dump", work);
    snprintf(dirB, sizeof dirB, "%s/dumpalloc", work);
    snprintf(errlog, sizeof errlog, "%s/stderr.log", work);
    snprintf(base, sizeof base, "%s/prof-live", work);
    if (mkdir(dirA, 0700) != 0 || mkdir(dirB, 0700) != 0) {
        printf("FAIL mkdir\n");
        return 1;
    }

    /* ================================================================== */
    /* 阶段 1：prof_init（--profile / 非 inspect 会话），攒一张两种权重的表 */
    /* ================================================================== */
    prof_init(vm, base);
    if (atomic_load(&vm->prof) == NULL) {
        printf("FAIL prof_init\n");
        return 1;
    }
    /* CPU：depth=3 的 main;outer;leaf 攒 3 ms；depth=1 的 leaf 攒 1 ms。 */
    g_frames[0] = 2;
    g_frames[1] = 1;
    g_frames[2] = 0;
    g_depth = 3;
    prof_collect(vm, p, 3000000);
    set_stack(1, 2);
    prof_collect(vm, p, 1000000);
    /* 分配：同一条 depth=3 栈 8192 字节，另两条 depth=1 栈各 4096。 */
    set_stack(3, 2);
    prof_collect_bytes(vm, p, 8192);
    set_stack(1, 2);
    prof_collect_bytes(vm, p, 4096);
    set_stack(1, 1);
    prof_collect_bytes(vm, p, 4096);
    /* 总量：4 ms/4000 μs、16384 字节、2 + 3 个样本。 */

    /* ---- (a) prof_dump_kinds：一轮一个 n、4 个文件 + top、零 stderr ---- */
    char top[4096];
    uint64_t seq1 = 0, seq2 = 0, seq3 = 0, seq4 = 0, seq5 = 0;
    stderr_begin(errlog);
    int mask = prof_dump_kinds(vm, dirA, PROF_CPU | PROF_ALLOC, 10, top, sizeof top, &seq1);
    long errlen = stderr_end();
    check("a.mask_all", mask,
          PROF_OUT_CPU_JSON | PROF_OUT_CPU_FOLDED | PROF_OUT_ALLOC_JSON | PROF_OUT_ALLOC_FOLDED);
    check("a.zero_stderr", errlen, 0);
    check("a.first_seq", (long long)seq1, 1);

    char path[700], json_cpu[700], json_alloc[700];
    snprintf(path, sizeof path, "%s/prof-1.json", dirA);
    check("a.prof_json_exists", file_exists(path), 1);
    snprintf(path, sizeof path, "%s/prof-1.folded", dirA);
    check("a.prof_folded_exists", file_exists(path), 1);
    snprintf(path, sizeof path, "%s/alloc-1.json", dirA);
    check("a.alloc_json_exists", file_exists(path), 1);
    snprintf(path, sizeof path, "%s/alloc-1.folded", dirA);
    check("a.alloc_folded_exists", file_exists(path), 1);
    /* 同一个 n：同一轮 dump 的两种图成对（§5.5）。 */
    snprintf(path, sizeof path, "%s/prof-2.json", dirA);
    check("a.no_seq_2", file_exists(path), 0);
    snprintf(path, sizeof path, "%s/alloc-2.json", dirA);
    check("a.no_alloc_seq_2", file_exists(path), 0);

    /* ---- (b) 内容：json 合法 + unit/endValue/weights、folded 根→叶 ------ */
    snprintf(json_cpu, sizeof json_cpu, "%s/prof-1.json", dirA);
    snprintf(json_alloc, sizeof json_alloc, "%s/alloc-1.json", dirA);
    char *cpu_j = slurp(json_cpu);
    char *alloc_j = slurp(json_alloc);
    check("b.cpu_json_readable", cpu_j != NULL, 1);
    check("b.alloc_json_readable", alloc_j != NULL, 1);
    check("b.cpu_json_balanced", json_balanced(cpu_j), 1);
    check("b.alloc_json_balanced", json_balanced(alloc_j), 1);
    check_str("b.cpu_unit", cpu_j, "\"unit\": \"microseconds\"");
    check_no_str("b.cpu_no_none", cpu_j, "\"none\"");
    check_str("b.cpu_endvalue", cpu_j, "\"endValue\": 4000");
    /* 两种权重共用一行表项（§5.8.1）：只攒过分配的那条栈在 CPU 图里权重是 0
     * —— 渲染器不替调用方裁表（与 --profile 逐字节不变的前提）。 */
    check_str("b.cpu_weights", cpu_j,
              "\"weights\": [\n        3000,\n        1000,\n        0\n      ]");
    /* 根→叶：samples 里是共享 frames 的下标序（leaf=0, outer=1, main=2）⇒ 2,1,0 */
    check_str("b.cpu_root_first", cpu_j, "[2 ,1 ,0]");
    check_str("b.alloc_unit", alloc_j, "\"unit\": \"none\"");
    check_no_str("b.alloc_no_microseconds", alloc_j, "microseconds");
    check_str("b.alloc_endvalue", alloc_j, "\"endValue\": 16384");
    check_str("b.alloc_weights", alloc_j,
              "\"weights\": [\n        8192,\n        4096,\n        4096\n      ]");
    free(cpu_j);
    free(alloc_j);

    snprintf(path, sizeof path, "%s/prof-1.folded", dirA);
    char *cpu_f = slurp(path);
    check_str("b.cpu_folded_leaf_last", cpu_f, "main;outer;leaf 3000\nleaf 1000\n");
    snprintf(path, sizeof path, "%s/alloc-1.folded", dirA);
    char *alloc_f = slurp(path);
    check_str("b.alloc_folded_leaf_last", alloc_f, "main;outer;leaf 8192\nleaf 4096\nouter 4096\n");
    free(cpu_f);
    free(alloc_f);

    /* ---- (c) top：与文件同一份快照（契约 4），分母 = endValue ------ */
    /* 上面的 75.0 就是 3000/4000 算出来的，4000 正是 (b) 里 prof-1.json 的
     * endValue —— 同一轮只会有一个 n，两边分母不可能各算一份。 */
    check_str("c.cpu_75", top, "cpu\t3000\t75.0\tmain;outer;leaf\n");
    check_str("c.cpu_25", top, "cpu\t1000\t25.0\tleaf\n");
    check_str("c.alloc_50", top, "alloc\t8192\t50.0\tmain;outer;leaf\n");
    check_str("c.alloc_25_leaf", top, "alloc\t4096\t25.0\tleaf\n");
    check_str("c.alloc_25_outer", top, "alloc\t4096\t25.0\touter\n");
    /* 权重 0 的条目（只攒过分配的那两条）**不**进 CPU 侧 top：文件里留着
     * 0 权重行（§5.8.1 一个渲染器不裁表），但 top 是给人看的榜，要裁。 */
    check_no_str("c.cpu_no_zero_weight", top, "cpu\t0\t");
    const char *cpu_at = strstr(top, "cpu\t");
    const char *alloc_at = strstr(top, "alloc\t");
    check("c.cpu_block_first", cpu_at != NULL && alloc_at != NULL && cpu_at < alloc_at, 1);

    /* ---- (c2) 每轮恰好一个 n：不跳号、不烧号，也别多写文件 -------- */
    char dirC[640];
    snprintf(dirC, sizeof dirC, "%s/dumptop", work);
    if (mkdir(dirC, 0700) != 0) {
        printf("FAIL mkdir dirC\n");
        return 1;
    }
    /* n 条上限：CPU 只取 1 条。 */
    char one[256];
    stderr_begin(errlog);
    mask = prof_dump_kinds(vm, dirC, PROF_CPU, 1, one, sizeof one, &seq2);
    errlen = stderr_end();
    check("c2.mask_cpu", mask, PROF_OUT_CPU_JSON | PROF_OUT_CPU_FOLDED);
    check("c2.zero_stderr", errlen, 0);
    check("c2.seq_no_burn", (long long)seq2, (long long)seq1 + 1);
    check_str("c2.top_n_first", one, "cpu\t3000\t75.0\tmain;outer;leaf\n");
    check_no_str("c2.top_n_second", one, "cpu\t1000");
    snprintf(path, sizeof path, "%s/prof-2.json", dirC);
    check("c2.file_uses_round_seq", file_exists(path), 1);
    /* 缓冲装不下：停在最后一个完整行（不留半行）。 */
    char tiny[24];
    stderr_begin(errlog);
    prof_dump_kinds(vm, dirC, PROF_CPU | PROF_ALLOC, 10, tiny, sizeof tiny, &seq3);
    errlen = stderr_end();
    check("c2.trunc_zero_stderr", errlen, 0);
    check("c2.trunc_seq", (long long)seq3, (long long)seq2 + 1);
    int tl = (int)strlen(tiny);
    check("c2.trunc_whole_lines", tl == 0 || tiny[tl - 1] == '\n', 1);
    check("c2.trunc_lt_cap", tl < (int)sizeof tiny, 1);
    /* cap<=1：也一定先把 out 置成空串（不留调用方的垃圾）。 */
    char cap1[1];
    cap1[0] = 'x';
    prof_dump_kinds(vm, dirC, PROF_CPU, 10, cap1, (int)sizeof cap1, &seq4);
    check("c2.cap1_empty", cap1[0] == '\0', 1);
    check("c2.cap1_seq", (long long)seq4, (long long)seq3 + 1);

    /* ---- (a2) 只带 PROF_ALLOC：只写 alloc-*（2 个文件），n 接着涨 ------ */
    stderr_begin(errlog);
    mask = prof_dump_kinds(vm, dirB, PROF_ALLOC, 0, NULL, 0, &seq5);
    errlen = stderr_end();
    check("a2.alloc_only_mask", mask, PROF_OUT_ALLOC_JSON | PROF_OUT_ALLOC_FOLDED);
    check("a2.alloc_only_zero_stderr", errlen, 0);
    check("a2.alloc_only_seq", (long long)seq5, (long long)seq4 + 1);
    snprintf(path, sizeof path, "%s/alloc-5.json", dirB);
    check("a2.alloc_only_json", file_exists(path), 1);
    snprintf(path, sizeof path, "%s/prof-5.json", dirB);
    check("a2.alloc_only_no_prof", file_exists(path), 0);

    /* ---- (e) 锁窗口：take 出锁之后锁是开的 ------------------------- */
    struct ProfState *ps = atomic_load(&vm->prof);
    ProfSnapshot snap;
    uint64_t seq = 0;
    check("e.take_ok", prof_snapshot_take(ps, &snap, &seq), 1);
    check("e.take_count", snap.count, 3);
    check("e.take_total_ns", (long long)snap.total_ns, 4000000);
    check("e.take_total_bytes", (long long)snap.total_bytes, 16384);
    check("e.take_total_samples", (long long)snap.total_samples, 2);
    check("e.take_total_alloc_samples", (long long)snap.total_alloc_samples, 3);
    /* 深拷贝：快照里的 frames 不是表里那份（改了快照不动表）。 */
    check("e.take_deep_copy", snap.count > 0 && snap.entries[0].frames != NULL, 1);
    /* 一次 take 就只 ++ 一次（不写死绝对值：相对上一轮的 n 判，
     * 「多 take 一次」的变异会在这里红）。 */
    check("e.take_seq_next", (long long)seq, (long long)seq5 + 1);
    TProfStateHead *head = (TProfStateHead *)(void *)ps;
    /* 镜像哨兵：镜像里摆全的那些字段必须与快照读出来的一致（错位就红）。 */
    check("e.mirror_total_bytes", (long long)head->total_bytes, (long long)snap.total_bytes);
    check("e.mirror_total_alloc_samples", (long long)head->total_alloc_samples,
          (long long)snap.total_alloc_samples);
    check("e.lock_free_after_take", pthread_mutex_trylock(&head->lock) == 0, 1);
    pthread_mutex_unlock(&head->lock);
    /* 镜像哨兵：拿着这把锁喂一个分配样本 —— trylock 抢不到 ⇒ 总量不动。
     * 错位的话这里会多记 4096（那条断言就是「上面判据拿的是真锁」的证据）。 */
    pthread_mutex_lock(&head->lock);
    set_stack(1, 2);
    prof_collect_bytes(vm, p, 4096);
    pthread_mutex_unlock(&head->lock);
    check("e.mirror_probe", (long long)snap_total_bytes(vm), 16384);
    /* 放开之后同一条栈照旧能记账（快照没把表锁死）。 */
    prof_collect_bytes(vm, p, 4096);
    check("e.table_alive_after_snapshot", (long long)snap_total_bytes(vm), 20480);
    prof_snapshot_free(&snap);
    /* 重复调安全（幂等）。 */
    prof_snapshot_free(&snap);
    check("e.snapshot_freed", snap.count, 0);

    /* ---- (d1) inspect_armed == 0：prof_finish 照旧写文件 + 打摘要 ---- */
    stderr_begin(errlog);
    prof_finish(vm);
    errlen = stderr_end();
    check("d1.summary_printed", errlen > 0, 1);
    char *summary = slurp(errlog);
    /* 关键文本（wall 那一段每跑不同，只钉到 "TA execution time"）。 */
    check_str("d1.samples_line", summary, "profiler: 2 samples, 4.0 ms TA execution time");
    check_str("d1.top_header", summary, "top-3 by self time:");
    check_str("d1.top_leaf", summary, "100.0%");
    check_str("d1.top_leaf_name", summary, "leaf");
    free(summary);
    snprintf(path, sizeof path, "%s.json", base);
    check("d1.json_written", file_exists(path), 1);
    snprintf(path, sizeof path, "%s.folded", base);
    check("d1.folded_written", file_exists(path), 1);
    check("d1.state_freed", atomic_load(&vm->prof) == NULL, 1);
    /* 幂等：状态已摘，第二次什么都不做（不崩溃、不再打一行）。 */
    stderr_begin(errlog);
    prof_finish(vm);
    errlen = stderr_end();
    check("d1.idempotent_silent", errlen, 0);

    /* ---- (d2) SIGUSR2 / --profile 的 arm：inspect_armed 被标回 0 ------ */
    char base3[640];
    snprintf(base3, sizeof base3, "%s/prof-arm", work);
    prof_arm(vm, base3); /* 薄封装 → prof_arm_kinds(PROF_CPU) → 标回 0 */
    set_stack(3, 2);
    prof_collect(vm, p, 1000000);
    stderr_begin(errlog);
    prof_finish(vm);
    errlen = stderr_end();
    check("d2.summary_printed", errlen > 0, 1);
    snprintf(path, sizeof path, "%s.json", base3);
    check("d2.json_written", file_exists(path), 1);
    check("d2.state_freed", atomic_load(&vm->prof) == NULL, 1);

    /* ---- (d3) inspect_armed == 1：prof_finish 只清表，零 stderr 零文件 - */
    char base2[640];
    snprintf(base2, sizeof base2, "%s/prof-inspect", work);
    check("d3.arm_kinds", prof_arm_kinds(vm, base2, PROF_CPU | PROF_ALLOC, 12), 1);
    set_stack(3, 2);
    prof_collect(vm, p, 2000000);
    prof_collect_bytes(vm, p, 4096);
    stderr_begin(errlog);
    prof_finish(vm);
    errlen = stderr_end();
    check("d3.zero_stderr", errlen, 0);
    snprintf(path, sizeof path, "%s.json", base2);
    check("d3.no_json", file_exists(path), 0);
    snprintf(path, sizeof path, "%s.folded", base2);
    check("d3.no_folded", file_exists(path), 0);
    check("d3.state_freed", atomic_load(&vm->prof) == NULL, 1);
    stderr_begin(errlog);
    prof_finish(vm);
    errlen = stderr_end();
    check("d3.idempotent_silent", errlen, 0);
    /* 纯 PROF_CPU 经 prof_arm_kinds（inspect 的认领点）也要标成 1。 */
    char base4[640];
    snprintf(base4, sizeof base4, "%s/prof-inspect-cpu", work);
    check("d3.arm_cpu_only", prof_arm_kinds(vm, base4, PROF_CPU, 12), 1);
    prof_collect(vm, p, 1000000);
    stderr_begin(errlog);
    prof_finish(vm);
    errlen = stderr_end();
    check("d3.cpu_only_zero_stderr", errlen, 0);
    snprintf(path, sizeof path, "%s.json", base4);
    check("d3.cpu_only_no_json", file_exists(path), 0);

    /* ---- (f) 目录不可写：写不出文件，但 top 照样从同一份快照出 -------- */
    char dirRo[640], baseRo[640];
    snprintf(dirRo, sizeof dirRo, "%s/readonly", work);
    snprintf(baseRo, sizeof baseRo, "%s/prof-ro", work);
    if (mkdir(dirRo, 0700) != 0 || chmod(dirRo, 0500) != 0) {
        printf("FAIL mkdir readonly\n");
        return 1;
    }
    check("f.arm", prof_arm_kinds(vm, baseRo, PROF_CPU | PROF_ALLOC, 12), 1);
    set_stack(3, 2);
    prof_collect(vm, p, 1000000);
    char topRo[1024];
    uint64_t seqRo = 0;
    stderr_begin(errlog);
    mask = prof_dump_kinds(vm, dirRo, PROF_CPU | PROF_ALLOC, 10, topRo, sizeof topRo, &seqRo);
    errlen = stderr_end();
    check("f.mask_none", mask, 0); /* 一张都没写成 */
    check("f.zero_stderr", errlen, 0);
    check("f.no_files", count_files(dirRo), 0);
    check_str("f.top_cpu_100", topRo, "cpu\t1000\t100.0\tmain;outer;leaf\n");
    /* take 已经发生 ⇒ n 照样占一个（不回收，所以下一轮是 2）。 */
    check("f.seq_one", (long long)seqRo, 1);
    stderr_begin(errlog);
    mask = prof_dump_kinds(vm, dirC, PROF_CPU, 10, topRo, sizeof topRo, &seqRo);
    errlen = stderr_end();
    check("f.next_round_seq", (long long)seqRo, 2);
    prof_finish(vm);
    check("f.state_freed", atomic_load(&vm->prof) == NULL, 1);
    chmod(dirRo, 0700); /* rm_tree 要能删 */

    /* ---- (g) 零权重条目：CPU 侧一条都没有、分母 0 不除零 ------------ */
    char dirG[640], baseG[640];
    snprintf(dirG, sizeof dirG, "%s/dumpzero", work);
    snprintf(baseG, sizeof baseG, "%s/prof-zero", work);
    if (mkdir(dirG, 0700) != 0) {
        printf("FAIL mkdir dirG\n");
        return 1;
    }
    check("g.arm", prof_arm_kinds(vm, baseG, PROF_CPU | PROF_ALLOC, 12), 1);
    set_stack(1, 0);                 /* 栈只到 main */
    prof_collect_bytes(vm, p, 4096); /* 只有分配权重，CPU 侧是 0 */
    char topG[1024];
    uint64_t seqG = 0;
    stderr_begin(errlog);
    mask = prof_dump_kinds(vm, dirG, PROF_CPU | PROF_ALLOC, 10, topG, sizeof topG, &seqG);
    errlen = stderr_end();
    check("g.mask_all", mask,
          PROF_OUT_CPU_JSON | PROF_OUT_CPU_FOLDED | PROF_OUT_ALLOC_JSON | PROF_OUT_ALLOC_FOLDED);
    check("g.zero_stderr", errlen, 0);
    check("g.seq_one", (long long)seqG, 1);
    /* 权重 0 的条目一条都不列；分配那侧照旧 100.0。 */
    check_no_str("g.cpu_no_entry", topG, "cpu\t");
    check_no_str("g.alloc_no_zero_weight", topG, "alloc\t0\t");
    check_str("g.alloc_100", topG, "alloc\t4096\t100.0\tmain\n");
    /* 空 CPU 图照写：endValue 0、weights 0，json 仍合法（不除零）。 */
    snprintf(path, sizeof path, "%s/prof-1.json", dirG);
    char *zero_j = slurp(path);
    check("g.cpu_json_readable", zero_j != NULL, 1);
    check("g.cpu_json_balanced", json_balanced(zero_j), 1);
    check_str("g.cpu_endvalue_0", zero_j, "\"endValue\": 0");
    check_str("g.cpu_weight_0", zero_j, "0\n      ]");
    free(zero_j);
    prof_finish(vm);
    check("g.state_freed", atomic_load(&vm->prof) == NULL, 1);

    /* ---- (h) MUTATION B：dump_seq 的 ++ 必须在 ps->lock 内 -------------
     * 为什么要钉：dump_seq 是「这是第几份快照」的凭据，必须与拷出来的那份表
     * 一一对应。++ 一旦挪出锁，两张表就能拿到同一个号（读-改-写不再原子）、
     * 持锁者也看得见号在自己手里变 —— 「号 → 表」这个映射就坏了。
     * 两条判据，正确实现恒真，变异下都变竞态（上面探针里的两个计数器）。 */
    char baseH[640];
    snprintf(baseH, sizeof baseH, "%s/prof-seq", work);
    check("h.arm", prof_arm_kinds(vm, baseH, PROF_CPU | PROF_ALLOC, 12), 1);
    struct ProfState *psH = atomic_load(&vm->prof);
    if (psH == NULL) {
        printf("FAIL h.prof_arm_kinds\n");
        return 1;
    }
    /* 表里有东西才像真的临界区（空表时 take 只摸两个总量）。 */
    set_stack(1, 2);
    prof_collect_bytes(vm, p, 4096);
    SeqProbe pr;
    pr.ps = psH;
    pr.head = (TProfStateHead *)(void *)psH;
    pr.takes = 20000;
    pr.rounds = 200000;
    pthread_t tk[PROBE_TAKERS], ob;
    int made = 0;
    for (int i = 0; i < PROBE_TAKERS; i++)
        if (pthread_create(&tk[i], NULL, probe_taker, &pr) == 0)
            made++;
    if (made != PROBE_TAKERS || pthread_create(&ob, NULL, probe_observer, &pr) != 0) {
        printf("FAIL h.pthread_create\n");
        return 1;
    }
    for (int i = 0; i < PROBE_TAKERS; i++)
        pthread_join(tk[i], NULL);
    pthread_join(ob, NULL);
    check("h.takes", (long long)atomic_load(&g_probe_takes), PROBE_TAKERS * 20000LL);
    check("h.no_dup_seq", (long long)atomic_load(&g_probe_dup), 0);
    check("h.seq_stable_under_lock", (long long)atomic_load(&g_probe_bad_lock), 0);
    /* 观察者必须真的抢到过锁（不然上面的 0 是废话），取者也真的跑完了。 */
    check("h.observer_ran", atomic_load(&g_probe_rounds) > 0, 1);
    prof_finish(vm);
    check("h.state_freed", atomic_load(&vm->prof) == NULL, 1);

    /* 一份 inspect 会话退出时，工作目录里不该多出任何一种 profiler 文件：
     * dump 目录里恰是那 4 个文件，dumpalloc 目录里恰是那 2 个。 */
    check("dirA.count", count_files(dirA), 4);
    check("dirB.count", count_files(dirB), 2);

    /* 收场清理（临时目录整个走）：先记下 g_bad，再删。
     * 不调 vm_free：fn_names 是测试的静态数组，vm_free 会 free 它。 */
    if (g_bad == 0) {
        printf("prof-dump ok\n");
    } else {
        printf("prof-dump: %d 条判据不符\n", g_bad);
    }
    rm_tree(dirA);
    rm_tree(dirB);
    rm_tree(dirC);
    rm_tree(dirG);
    rm_tree(dirRo);
    rm_tree(work);
    free(mem);
    return g_bad == 0 ? 0 : 1;
}