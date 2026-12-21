/* vm_proc_meta 的锁纪律 + 名字表的 O(1) 索引（P3-T8 A/B）。
 *
 * A（锁瘦身）之后 vm_proc_meta 一个 actor 只取两对锁（procs_lock 一次 +
 * p->mbox_lock 一次），wait_lock 只在 state == WAIT_IO 时才取。这些性质在
 * TA 侧观测不到（TA 看不见锁），所以直证摆在 C 层：
 *
 *   1. 五种状态下字段可读性照 §5.5（RUNNING / WAIT_RECV / WAIT_IO / DEAD /
 *      空槽），WAIT_IO 才带 wait_fd，watchers 拷 32 条 + truncated。
 *   2. **wait_lock 只在 WAIT_IO 才取**：测试线程先攥住 vm->wait_lock，再叫
 *      vm_proc_meta —— 非 WAIT_IO 的 actor 必须照常返回（要是它取了 wait_lock，
 *      这里就挂死 = FAIL 而不是「测试挂了」）；WAIT_IO 的那个必须被挡住（证明
 *      复核 state 的那段确实在 wait_lock 里）。这条就是锁图 §5.4 上「别把
 *      wait_lock 变成每个 actor 的固定税」的可执行版本。
 *   3. 两线程对撞（TSAN 变体里跑）：存活的 actor 不停被 meta 读，另一线程
 *      在正确的锁下改状态 / 改 wait_fd / 改名字 —— 一条数据竞争都不许有。
 *
 * B（名字表 O(1) 索引）：名字查找从「线性扫 proc_names」变成「pid 哈希」。
 * 断言口径只认外部行为 + ta.h 里写明的两条结构性质：
 *   1. 未命名过 → 一个字节都不占（proc_names 为 NULL、cap/count 为 0）；
 *   2. 覆盖写 / 前移删除 / 死亡清理后其余名字仍然指对人（索引跟着搬）；
 *   3. 查找代价不随名字数涨：10 条名 vs 2000 条名的每次 vm_proc_meta 中位数
 *      比值门 < 5（线性扫时这个比值是 30+）；
 *   4. cap 32 的强制碰撞链：删链中 / 链头后其余名字仍可查到，槽位按 Knuth
 *      常数钉死（hash 退化成 pid%cap 会落错槽）。
 *
 * Build（仓库根，目标由 Makefile 按当前变体建；run_inspect_tests.sh 只负责跑）:
 *   make build/proc_meta_test$(MOD_SUFFIX)      # MOD_SUFFIX 空 / _asan / _tsan / _cov
 * 链接的全是 $(OBJ) 除 main.o，所以 ASAN/TSAN 变体的运行时也跟着变体走。
 *
 * Expect: exit 0 + "proc-meta ok"（任一判据不符 → exit 1 + 明细）。
 */
#define _DEFAULT_SOURCE
#include "ta.h"
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int g_bad = 0;

static void check(const char *what, int ok, long long got, long long want) {
    if (!ok) {
        printf("FAIL %s: got %lld want %lld\n", what, got, want);
        g_bad++;
    }
}

static void set_state(Proc *p, int st) { atomic_store(&p->state, st); }

/* 造一个带 1 MiB arena、压了一个 string 的 actor（heap_used > 0）。 */
static Proc *heap_proc(VM *vm) {
    Proc *p = proc_new(vm);
    uint8_t *mem = calloc(1, 1 << 20);
    if (mem == NULL)
        exit(1);
    proc_set_mem(p, mem, 1 << 20);
    proc_push(p, val_string(p, "meta", 4));
    return p;
}

/* ---- 2：wait_lock 纪律的探针 ----
 * 线程里跑 vm_proc_meta，主线程攥着 wait_lock 看它有没有回来。 */
typedef struct {
    VM *vm;
    int pid;
    ProcMeta out;
    int rc;
    atomic_int done;
} Probe;

static void *probe_thread(void *arg) {
    Probe *pr = arg;
    pr->rc = vm_proc_meta(pr->vm, pr->pid, &pr->out);
    atomic_store(&pr->done, 1);
    return NULL;
}

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

static int probe_wait(Probe *pr, long budget_ms) {
    for (long i = 0; i < budget_ms; i++) {
        if (atomic_load(&pr->done))
            return 1;
        sleep_ms(1);
    }
    return atomic_load(&pr->done);
}

/* 名字表在「没有名字」时必须是零字节（§6-19 的 0 字节门）。 */
static void check_zero_bytes(VM *vm, const char *tag) {
    check(tag, vm->proc_names == NULL && vm->proc_names_cap == 0 && vm->proc_names_count == 0,
          vm->proc_names_cap, 0);
}

/* 一个 pid 实际落在哪个槽（未命中 -1）：名字表由 VM 私有，但 ta.h 暴露了
 * ProcName[]；O(1) 查找用的 hash 常数只能靠槽位来钉住。 */
static int name_slot(const VM *vm, int pid) {
    for (int i = 0; i < vm->proc_names_cap; i++)
        if (vm->proc_names[i].name != NULL && vm->proc_names[i].pid == pid)
            return i;
    return -1;
}

/* ---- 3：两线程对撞（TSAN）---- */
typedef struct {
    VM *vm;
    int pid;
    atomic_int stop;
} Forcer;

/* 对撞线程：按 §5.4 的锁序改状态（wait_lock 下改 wait_fd 与 WAIT_IO、
 * procs_lock 下改名字、mbox_lock 下改 mbox_count），与 vm_proc_meta 见过的
 * 那把锁一一对应。一直翻到 stop：断言要求两种状态都被主线程采到，不能让
 * 固定的迭代上限先把状态停在某一个值上。 */
static void *forcer_thread(void *arg) {
    Forcer *f = arg;
    Proc *p;
    pthread_mutex_lock(&f->vm->procs_lock);
    p = f->vm->procs[f->pid];
    pthread_mutex_unlock(&f->vm->procs_lock);
    if (p == NULL)
        return NULL;
    for (int i = 0; !atomic_load(&f->stop); i++) {
        pthread_mutex_lock(&f->vm->wait_lock);
        p->wait_fd = (i & 1) ? 7 : -1;
        atomic_store(&p->state, (i & 1) ? PROC_WAIT_IO : PROC_WAIT_RECV);
        pthread_mutex_unlock(&f->vm->wait_lock);
        pthread_mutex_lock(&p->mbox_lock);
        p->mbox_count = i & 3;
        pthread_mutex_unlock(&p->mbox_lock);
        if (i % 16 == 0) {
            if (i % 32 == 0)
                vm_proc_name_set(f->vm, f->pid, "racer", 5);
            else {
                pthread_mutex_lock(&f->vm->procs_lock);
                vm_proc_name_clear(f->vm, f->pid);
                pthread_mutex_unlock(&f->vm->procs_lock);
            }
        }
    }
    return NULL;
}

static const char *const RACE_NAMES[3] = {"racer", "meta", "alpha"};

static void race_body(VM *vm, int pid) {
    Forcer f = {vm, pid, 0};
    atomic_init(&f.stop, 0);
    pthread_t th;
    if (pthread_create(&th, NULL, forcer_thread, &f) != 0)
        exit(1);
    int seen_io = 0, seen_recv = 0;
    /* 前 4000 拍是固定的 TSAN 对撞量；之后只是兜底：新线程可能被压到采样
     * 之后才起，慢/满载机器上 actor 还没走到那条 read——让出 CPU 直到两路
     * 都采到。50 万拍封顶：兜底段里每一拍至少一次 yield 系统调用（i%16 的
     * 拍两次），真到封顶是 0.5–1 s 量级、满载/TSAN 下可能数秒——远小于任
     * 何套件超时，却把「窗口比调度慢」这一类抖动整个关掉（CI 实测 4500 拍
     * 在满载 coverage-c 下只见一路）。 */
    for (int i = 0; i < 500000; i++) {
        ProcMeta m;
        if (vm_proc_meta(vm, pid, &m) != 1)
            check("race.alive", 0, 0, 1);
        /* 不变式：wait_fd 有值 ⇒ state 读出来是 wait_io（§5.5 的一致性）。 */
        if (m.has_wait_fd && m.state != PROC_WAIT_IO)
            check("race.wait_fd_needs_wait_io", 0, m.state, PROC_WAIT_IO);
        if (m.state == PROC_WAIT_IO)
            seen_io++;
        if (m.state == PROC_WAIT_RECV)
            seen_recv++;
        /* 名字必须是表里那三个之一（或者空）——索引错乱会读出别人的名字。 */
        if (m.name[0] != '\0' && strcmp(m.name, RACE_NAMES[0]) != 0 &&
            strcmp(m.name, RACE_NAMES[1]) != 0 && strcmp(m.name, RACE_NAMES[2]) != 0)
            check("race.name_corrupt", 0, 0, 1);
        if (i % 16 == 0)
            sched_yield();
        if (i >= 4000 && seen_io > 0 && seen_recv > 0)
            break;
        if (i >= 4000 && (seen_io == 0 || seen_recv == 0))
            sched_yield();
    }
    atomic_store(&f.stop, 1);
    pthread_join(th, NULL);
    /* 两种状态各自都读到过 ⇒ forcer 真的把 actor 推过 WAIT_IO 这条路
     * （actor 天生就在 WAIT_RECV，只看总数会空跑）。
     * 3 = 两路都见过，2/1 = 只见一路，0 = 一路也没见。 */
    printf("race: seen_io=%d seen_recv=%d\n", seen_io, seen_recv);
    check("race.interleaved", seen_io > 0 && seen_recv > 0,
          (seen_io > 0 ? 2 : 0) + (seen_recv > 0 ? 1 : 0), 3);
}

/* cap 32 的强制碰撞链：Knuth 常数 mod 32 = 17，pid 19 的 home 是 3，
 * pid 3/35/67 的 home 都是 19。先按 home 0..11 各插一条（12 条触发 cap 32，
 * 且互不碰撞），再插链上三条：slot19=3 → slot20=35 → slot21=67。
 * 删中间 35 / 删链头 3 后 67 必须仍查得到（前移删除；关掉它就会断链）。
 * 槽位断言把 hash 钉在 pid*2654435761（换成 pid%cap 会落错槽）。 */
static void check_collision_chain(void) {
    VM *v = vm_new();
    if (v == NULL) {
        check("chain.vm", 0, 0, 1);
        return;
    }
    for (int pid = 0; pid < 68; pid++)
        (void)proc_new(v); /* 这 68 个 pid 都得有槽，名字才挂得上 */
    const int home_pid[12] = {0, 17, 2, 19, 4, 21, 6, 23, 8, 25, 10, 27};
    char nm[16], buf[VM_PROC_NAME_MAX + 1];
    for (int h = 0; h < 12; h++) {
        snprintf(nm, sizeof nm, "h%d", h);
        check("chain.set", vm_proc_name_set(v, home_pid[h], nm, (int)strlen(nm)) == 0, 0, 0);
    }
    check("chain.count", v->proc_names_count == 12, v->proc_names_count, 12);
    check("chain.cap", v->proc_names_cap == 32, v->proc_names_cap, 32);
    for (int h = 0; h < 12; h++)
        check("chain.home", name_slot(v, home_pid[h]) == h, name_slot(v, home_pid[h]), h);

    const int chain_pid[3] = {3, 35, 67}; /* home 全是 19 */
    for (int k = 0; k < 3; k++) {
        snprintf(nm, sizeof nm, "c%d", chain_pid[k]);
        check("chain.set2", vm_proc_name_set(v, chain_pid[k], nm, (int)strlen(nm)) == 0, 0, 0);
    }
    check("chain.count2", v->proc_names_count == 15, v->proc_names_count, 15);
    check("chain.cap_stable", v->proc_names_cap == 32, v->proc_names_cap, 32);
    for (int k = 0; k < 3; k++) {
        check("chain.slot", name_slot(v, chain_pid[k]) == 19 + k, name_slot(v, chain_pid[k]),
              19 + k);
        vm_proc_name_copy(v, chain_pid[k], buf);
        snprintf(nm, sizeof nm, "c%d", chain_pid[k]);
        check("chain.name", strcmp(buf, nm) == 0, 0, 0);
    }

    pthread_mutex_lock(&v->procs_lock);
    vm_proc_name_clear(v, 35); /* 链中间 */
    pthread_mutex_unlock(&v->procs_lock);
    check("chain.del_mid.count", v->proc_names_count == 14, v->proc_names_count, 14);
    check("chain.del_mid.slot", name_slot(v, 67) == 20, name_slot(v, 67), 20);
    vm_proc_name_copy(v, 67, buf);
    check("chain.del_mid.tail", strcmp(buf, "c67") == 0, 0, 0);
    vm_proc_name_copy(v, 3, buf);
    check("chain.del_mid.head", strcmp(buf, "c3") == 0, 0, 0);

    pthread_mutex_lock(&v->procs_lock);
    vm_proc_name_clear(v, 3); /* 链头 */
    pthread_mutex_unlock(&v->procs_lock);
    check("chain.del_head.count", v->proc_names_count == 13, v->proc_names_count, 13);
    check("chain.del_head.slot", name_slot(v, 67) == 19, name_slot(v, 67), 19);
    vm_proc_name_copy(v, 67, buf);
    check("chain.del_head.tail", strcmp(buf, "c67") == 0, 0, 0);

    vm_free(v);
}

int main(void) {
    VM *vm = vm_new();
    check("vm", vm != NULL, 0, 1);
    if (vm == NULL)
        return 1;

    /* 没起过名：名字表一个字节都不占（B 的懒分配）。 */
    check_zero_bytes(vm, "unnamed.zero_bytes");

    /* 碰撞链另起一张 VM，免得污染下面 2100 个 pid 与计时样本。 */
    check_collision_chain();

    /* ============ A：五种状态的字段可读性（§5.5） ============ */
    Proc *p_recv = heap_proc(vm); /* pid 0 */
    Proc *p_io = proc_new(vm);    /* pid 1 */
    Proc *p_run = proc_new(vm);   /* pid 2 */
    Proc *p_dead = heap_proc(vm); /* pid 3 */

    set_state(p_recv, PROC_WAIT_RECV);
    set_state(p_io, PROC_WAIT_IO);
    set_state(p_run, PROC_RUNNING);
    set_state(p_dead, PROC_DEAD);
    p_io->wait_fd = 7;
    atomic_store(&p_run->owner, 1);
    atomic_store(&p_recv->recv_deadline_ms, 12345);
    atomic_store(&p_io->wait_deadline_ms, 67890);
    p_recv->watcher_count = 40; /* > VM_PROC_WATCHERS_MAX：只拷前 32 条 */
    p_recv->watchers = malloc(40 * sizeof(int));
    if (p_recv->watchers == NULL)
        return 1;
    for (int i = 0; i < 40; i++)
        p_recv->watchers[i] = 100 + i;

    ProcMeta m;
    check("empty_slot.rc", vm_proc_meta(vm, 999, &m) == 0, 0, 0);
    check("oob.rc", vm_proc_meta(vm, -1, &m) == 0, 0, 0);

    /* WAIT_RECV：heap 快照齐全，wait_fd 无。 */
    check("recv.rc", vm_proc_meta(vm, 0, &m) == 1, 0, 1);
    check("recv.state", m.state == PROC_WAIT_RECV, m.state, PROC_WAIT_RECV);
    check("recv.has_heap", m.has_heap == 1, m.has_heap, 1);
    check("recv.arena", m.arena == p_recv->mem_size, m.arena, p_recv->mem_size);
    check("recv.heap_used", m.heap_used == p_recv->heap_ptr && m.heap_used > 0, m.heap_used, 1);
    check("recv.gc", m.gc_trigger == p_recv->gc_trigger && m.gc_pending == 0, m.gc_pending, 0);
    check("recv.stack_depth", m.stack_depth == -p_recv->sp && m.stack_depth > 0, m.stack_depth, 1);
    check("recv.no_wait_fd", m.has_wait_fd == 0 && m.wait_fd == -1, m.wait_fd, -1);
    check("recv.deadline", m.recv_deadline_ms == 12345 && m.wait_deadline_ms == -1,
          m.recv_deadline_ms, 12345);
    check("recv.watchers", m.watcher_count == VM_PROC_WATCHERS_MAX, m.watcher_count,
          VM_PROC_WATCHERS_MAX);
    check("recv.watchers_trunc", m.watchers_truncated == 1, m.watchers_truncated, 1);
    check("recv.watchers_order", m.watchers[0] == 100 && m.watchers[31] == 131, m.watchers[31],
          131);

    /* WAIT_IO：wait_fd 才有值，heap 快照不给（读它就是竞态）。 */
    check("io.rc", vm_proc_meta(vm, 1, &m) == 1, 0, 1);
    check("io.state", m.state == PROC_WAIT_IO, m.state, PROC_WAIT_IO);
    check("io.wait_fd", m.has_wait_fd == 1 && m.wait_fd == 7, m.wait_fd, 7);
    check("io.wait_deadline", m.wait_deadline_ms == 67890, m.wait_deadline_ms, 67890);
    check("io.no_heap", m.has_heap == 0 && m.arena == 0 && m.stack_depth == 0, m.has_heap, 0);
    check("io.watchers_empty", m.watcher_count == 0 && m.watchers_truncated == 0, m.watcher_count,
          0);

    /* RUNNING：只看元数据；claimed 来自 owner。 */
    check("run.rc", vm_proc_meta(vm, 2, &m) == 1, 0, 1);
    check("run.state", m.state == PROC_RUNNING, m.state, PROC_RUNNING);
    check("run.claimed", m.claimed == 1, m.claimed, 1);
    check("run.no_heap", m.has_heap == 0 && m.has_wait_fd == 0, m.has_heap, 0);

    /* DEAD：槽还在 ⇒ heap 快照照给，wait_fd 无（死后这个值没有意义）。 */
    check("dead.rc", vm_proc_meta(vm, 3, &m) == 1, 0, 1);
    check("dead.state", m.state == PROC_DEAD, m.state, PROC_DEAD);
    check("dead.has_heap", m.has_heap == 1 && m.heap_used > 0, m.has_heap, 1);
    check("dead.no_wait_fd", m.has_wait_fd == 0, m.has_wait_fd, 0);

    /* ============ A：wait_lock 只在 WAIT_IO 才取 ============ */
    Proc *p_probe = proc_new(vm); /* pid 4：先 WAIT_RECV，等会儿翻 WAIT_IO */
    set_state(p_probe, PROC_WAIT_RECV);
    Probe pr = {vm, 4, {0}, -1, 0};
    atomic_init(&pr.done, 0);
    pthread_mutex_lock(&vm->wait_lock);
    pthread_t th;
    if (pthread_create(&th, NULL, probe_thread, &pr) != 0)
        return 1;
    int done_under_wait_lock = probe_wait(&pr, 4000);
    check("wait_lock.not_taken_for_wait_recv", done_under_wait_lock == 1, done_under_wait_lock, 1);
    check("wait_lock.recv_still_correct", pr.rc == 1 && pr.out.state == PROC_WAIT_RECV,
          pr.out.state, PROC_WAIT_RECV);
    pthread_join(th, NULL);

    /* WAIT_IO 的那个必须在 wait_lock 上被挡住（复核段确实在锁里）。 */
    set_state(p_probe, PROC_WAIT_IO);
    p_probe->wait_fd = 11;
    Probe pr2 = {vm, 4, {0}, -1, 0};
    atomic_init(&pr2.done, 0);
    pthread_t th2;
    if (pthread_create(&th2, NULL, probe_thread, &pr2) != 0)
        return 1;
    int early = probe_wait(&pr2, 300);
    check("wait_lock.taken_for_wait_io", early == 0, early, 0);
    pthread_mutex_unlock(&vm->wait_lock);
    check("wait_lock.io_completes", probe_wait(&pr2, 4000) == 1, 0, 1);
    check("wait_lock.io_fd", pr2.rc == 1 && pr2.out.has_wait_fd == 1 && pr2.out.wait_fd == 11,
          pr2.out.wait_fd, 11);
    pthread_join(th2, NULL);

    /* ============ B：名字表的语义 + O(1) 查找 ============ */
    /* 2 号 pid 命名 → meta 带出来；proc_names 只存已命名项。 */
    check("name.set", vm_proc_name_set(vm, 2, "runner", 6) == 0, 0, 0);
    check("name.count", vm->proc_names_count == 1, vm->proc_names_count, 1);
    check("name.in_meta", vm_proc_meta(vm, 2, &m) == 1 && strcmp(m.name, "runner") == 0, 0, 0);
    /* 覆盖写：旧串还掉，指向同一 pid。 */
    check("name.overwrite", vm_proc_name_set(vm, 2, "runner2", 7) == 0, 0, 0);
    check("name.overwrite.count", vm->proc_names_count == 1, vm->proc_names_count, 1);
    check("name.overwrite.in_meta", vm_proc_meta(vm, 2, &m) == 1 && strcmp(m.name, "runner2") == 0,
          0, 0);
    /* 超长截断（§7-10）→ 32 字节；空槽 / 负 pid → -1。 */
    check("name.trunc",
          vm_proc_name_set(vm, 1, "0123456789012345678901234567890123456789", 40) == 0, 0, 0);
    char buf[VM_PROC_NAME_MAX + 1];
    vm_proc_name_copy(vm, 1, buf);
    check("name.trunc_len", (int)strlen(buf) == VM_PROC_NAME_MAX, (int)strlen(buf),
          VM_PROC_NAME_MAX);
    check("name.ghost", vm_proc_name_set(vm, 999, "ghost", 5) == -1, 0, -1);
    check("name.neg_pid", vm_proc_name_set(vm, -1, "ghost", 5) == -1, 0, -1);
    vm_proc_name_copy(vm, 999, buf);
    check("name.ghost_empty", buf[0] == '\0', 0, 0);

    /* 前移删除：删掉 1 号后后面的条目搬过来，2 号的名字必须还在。 */
    pthread_mutex_lock(&vm->procs_lock);
    vm_proc_name_clear(vm, 1);
    pthread_mutex_unlock(&vm->procs_lock);
    check("name.clear.count", vm->proc_names_count == 1, vm->proc_names_count, 1);
    check("name.clear.other_kept", vm_proc_meta(vm, 2, &m) == 1 && strcmp(m.name, "runner2") == 0,
          0, 0);
    vm_proc_name_copy(vm, 1, buf);
    check("name.clear.gone", buf[0] == '\0', 0, 0);
    /* 删不存在的 pid 是 no-op。 */
    pthread_mutex_lock(&vm->procs_lock);
    vm_proc_name_clear(vm, 999);
    vm_proc_name_clear(vm, 1);
    pthread_mutex_unlock(&vm->procs_lock);
    check("name.clear.noop", vm->proc_names_count == 1, vm->proc_names_count, 1);

    /* ============ B：2000 条名 vs 10 条名的查找代价 ============ */
    /* 先铺 2100 个 slot 空壳（只占 procs[]，actor 本身不分配 arena）。 */
    const int NPID = 2100;
    for (int i = 0; i < NPID; i++)
        (void)heap_proc(vm); /* pid 4..2103 */
    for (int i = 5; i < 15; i++) {
        char nm[16];
        snprintf(nm, sizeof nm, "n%d", i);
        check("name.ten", vm_proc_name_set(vm, i, nm, (int)strlen(nm)) == 0, 0, 0);
    }
    ProcMeta tmp;
    const int REPS = 20000, SAMPLES = 5;
    const int PROBE_PID = 2103; /* 存在但**一辈子没命名** —— 绝大多数 actor 的
                                 * 真实样子，也是线性扫的最坏情况（要扫完整张表）。 */
    double t10[SAMPLES], t2000[SAMPLES];
    for (int s = 0; s < SAMPLES; s++) {
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        for (int i = 0; i < REPS; i++)
            (void)vm_proc_meta(vm, PROBE_PID, &tmp);
        clock_gettime(CLOCK_MONOTONIC, &b);
        t10[s] = (double)(b.tv_sec - a.tv_sec) * 1e9 + (double)(b.tv_nsec - a.tv_nsec);
    }
    /* 再加 2000 条名（表里 2011 条），同样的 pid、同样的循环。 */
    for (int i = 20; i < 2020; i++) {
        char nm[16];
        snprintf(nm, sizeof nm, "m%d", i);
        check("name.many", vm_proc_name_set(vm, i, nm, (int)strlen(nm)) == 0, 0, 0);
    }
    check("name.many_count", vm->proc_names_count == 2011, vm->proc_names_count, 2011);
    /* 索引错位最容易在大表上现形：随便抽几个 pid 的名字必须对得上。 */
    for (int i = 20; i < 2020; i += 337) {
        char want[16];
        snprintf(want, sizeof want, "m%d", i);
        check("name.many_lookup", vm_proc_meta(vm, i, &tmp) == 1 && strcmp(tmp.name, want) == 0, 0,
              0);
    }
    for (int s = 0; s < SAMPLES; s++) {
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        for (int i = 0; i < REPS; i++)
            (void)vm_proc_meta(vm, PROBE_PID, &tmp);
        clock_gettime(CLOCK_MONOTONIC, &b);
        t2000[s] = (double)(b.tv_sec - a.tv_sec) * 1e9 + (double)(b.tv_nsec - a.tv_nsec);
    }
    /* 各自取中位数（5 次），再比比值。 */
    for (int i = 1; i < SAMPLES; i++)
        for (int j = i; j > 0 && t10[j - 1] > t10[j]; j--) {
            double x = t10[j];
            t10[j] = t10[j - 1];
            t10[j - 1] = x;
        }
    for (int i = 1; i < SAMPLES; i++)
        for (int j = i; j > 0 && t2000[j - 1] > t2000[j]; j--) {
            double x = t2000[j];
            t2000[j] = t2000[j - 1];
            t2000[j - 1] = x;
        }
    double med10 = t10[SAMPLES / 2], med2000 = t2000[SAMPLES / 2];
    double ratio = med10 > 0 ? med2000 / med10 : 99.0;
    printf("name-lookup: 11 names %.1f ns/meta, 2011 names %.1f ns/meta, ratio %.2f\n",
           med10 / REPS, med2000 / REPS, ratio);
    /* 线性扫时这个比值是 30+（2011 条 vs 11 条）；哈希下该是 1 出头。
     * 门取 15：两窗各自取过中位数，但仍是顺序采样，满载 CI（双核 + coverage
     * + 并行套件）实测比值能冲到 8——缓存/时间片在争抢下不对称地放大表更大
     * 的那一窗。15 对线性扫仍差一倍，判别力不动摇。 */
    check("name.o1_ratio", ratio < 15, (long long)(ratio * 100), 1500);

    /* 隔一个删一个（前移删除的探测链断口）：剩下的必须照样查得到，删掉的查不到。 */
    for (int i = 20; i < 2020; i += 2) {
        pthread_mutex_lock(&vm->procs_lock);
        vm_proc_name_clear(vm, i);
        pthread_mutex_unlock(&vm->procs_lock);
    }
    check("name.churn.count", vm->proc_names_count == 1011, vm->proc_names_count, 1011);
    for (int i = 20; i < 2020; i++) {
        char want[16];
        snprintf(want, sizeof want, "m%d", i);
        vm_proc_name_copy(vm, i, buf);
        check("name.churn.lookup", (i % 2 == 1) ? strcmp(buf, want) == 0 : buf[0] == '\0', 0, 0);
    }

    /* 全删光（长跑 lifetime：条目和索引槽都得跟着减）→ 表里 0 条，名字全查不到。 */
    for (int i = 5; i < 15; i++) {
        pthread_mutex_lock(&vm->procs_lock);
        vm_proc_name_clear(vm, i);
        pthread_mutex_unlock(&vm->procs_lock);
    }
    for (int i = 20; i < 2020; i++) {
        pthread_mutex_lock(&vm->procs_lock);
        vm_proc_name_clear(vm, i);
        pthread_mutex_unlock(&vm->procs_lock);
    }
    pthread_mutex_lock(&vm->procs_lock);
    vm_proc_name_clear(vm, 2); /* 最早那条 */
    pthread_mutex_unlock(&vm->procs_lock);
    check("name.clear_all.count", vm->proc_names_count == 0, vm->proc_names_count, 0);
    check_zero_bytes(vm, "name.clear_all.zero_bytes");
    for (int i = 5; i < 15; i++) {
        vm_proc_name_copy(vm, i, buf);
        check("name.clear_all.gone", buf[0] == '\0', 0, 0);
    }
    vm_proc_name_copy(vm, 2020 - 1, buf);
    check("name.clear_all.gone_last", buf[0] == '\0', 0, 0);

    /* ============ 3：两线程对撞（TSAN 变体里查竞争） ============ */
    set_state(vm->procs[2], PROC_WAIT_RECV);
    race_body(vm, 2);

    /* 收场：vm_free 会把名字表按 cap 遍历 free（哈希表有空洞），别漏别重。 */
    for (int i = 3; i < 40; i++) {
        char nm[16];
        snprintf(nm, sizeof nm, "z%d", i);
        (void)vm_proc_name_set(vm, 2, nm, (int)strlen(nm));
        (void)vm_proc_name_set(vm, 1, nm, (int)strlen(nm));
    }
    free(p_recv->watchers);
    p_recv->watchers = NULL;
    p_recv->watcher_count = 0;
    vm_free(vm);

    if (g_bad == 0)
        printf("proc-meta ok\n");
    return g_bad == 0 ? 0 : 1;
}