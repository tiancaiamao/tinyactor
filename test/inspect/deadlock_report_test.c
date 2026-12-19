/* 空转死锁判据的直证（P3-T9b）：TA 侧的 driver 偶发假 deadlock。
 *
 * 判据「runq 空 && 无忙 worker && wait 表空」不是不会成立的不变量 —— 唤醒
 * 交接那两步之间它正好成立：投递方（io poller / mailbox 投递 / proc_die 清算
 * 以外的所有唤醒路径）先把 state 发布成 PROC_RUNNING 并摘掉 wait 表，之后才
 * 走到 runq_enqueue。这一段里 busy_workers / rq_count / wait_count 三个数全为
 * 0，而「活」明明在手 —— 只是还没入队。
 * 真因：判据把窗口写成「连续采到 2 拍」，但采样者一侧没有 100ms 的拍子：
 * worker 只要被 runq_enqueue 的 cond_signal 叫醒、或进 rq_lock 时发现
 * rq_count != 0，就整个跳过 cond_timedwait 直接采下一拍，两拍间隔是微秒级。
 * 于是微秒~毫秒级的交接瞬态也能凑满 2 拍 → fatal 并 exit 1（caller 看成
 * 死锁）。负载越高、抢 rq_lock 越久，瞬态越长，复现率越高。
 *
 * 这里在 C 层把那个瞬态摆出来（TA 侧摆不出「摘表已完成、入队未发生」）：
 *   场景 A（假死锁）：entry 摆成交接窗里的样子 —— state 已发布成
 *     PROC_RUNNING、不在 wait 表、不在 runq、没有 worker 手上有活 —— 按住
 *     HANDOFF_MS；同时用 runq_enqueue + 立刻 runq_trydequeue 复刻交接期间的
 *     那份信号风暴（入队把停在 rq_cond 上的 worker 叫醒、活立刻被别人取走，
 *     谁也没拿到活 ⇒ 被叫醒的 worker 直接采到一拍空）。修复前：同一个
 *     worker 的两拍都落在窗里 → fatal。修复后（连续空窗 ≥ 200ms 才报）：
 *     窗只有 HANDOFF_MS，判据凑不满，VM 活到测试自己 vm_request_stop。
 *   场景 B（真死锁照旧要报）：同样摆出空窗，但按住 DEAD_WINDOW_MS 且不发
 *     信号 —— 判据必须照旧 fatal 并退 1，证明修复没把检测关掉。
 * 每个场景各跑在 fork 出来的子进程里（fatal 的出口是 exit(1)，进程级）。
 *
 * Build（仓库根，目标由 Makefile 按当前变体建；run_inspect_tests.sh 只负责跑）:
 *   make build/deadlock_report_test$(MOD_SUFFIX)
 *
 * Expect: exit 0 + "deadlock-report ok"（任一场景不符 → exit 1 + 明细）。
 */
#include "ta.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define NWORKERS 4    /* worker 数只是让「谁抢到那口活」多几个候选人 */
#define HANDOFF_MS 60 /* 场景 A 的交接窗：远大于两拍间隔，远小于 200ms 判据 */
#define DEAD_WINDOW_MS 600 /* 场景 B 按住多久（判据 200ms 起报，留 3× 余量） */

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* 复刻交接期间的「入队即被取走」：runq_enqueue 的 cond_signal 叫醒停在
 * rq_cond 上的 worker，活立刻被本线程取回 —— 谁也没拿到活，被叫醒的 worker
 * 先在检查之后、rq_lock 之前落地一拍空。 */
static void wake_storm(VM *vm, int decoy_pid, int ms) {
    int64_t t0 = now_ms();
    while (now_ms() - t0 < ms) {
        for (int i = 0; i < 8; i++) {
            runq_enqueue(vm, decoy_pid);
            (void)runq_trydequeue(vm);
        }
        sched_yield();
    }
}

typedef struct {
    VM *vm;
    Proc *entry;
    int decoy_pid;
    int mode; /* 0 = 交接窗（不许报 deadlock），1 = 真空转（必须报） */
} Ctx;

static void *scenario(void *arg) {
    Ctx *c = arg;
    VM *vm = c->vm;
    Proc *entry = c->entry;

    if (c->mode == 1) {
        /* 真死锁：entry 活着（在 procs[] 里）、状态不是 RUNNING、既不在 runq
         * 也不在 wait 表 —— 没有任何东西能再唤醒它。按住足够长，判据必须报。 */
        atomic_store(&entry->state, PROC_WAIT_IO);
        vm_wait_unregister(vm, entry);
        usleep(DEAD_WINDOW_MS * 1000);
        vm_request_stop(vm);
        return NULL;
    }

    /* 场景 A：三轮。每轮先把 entry 挂回 wait 表（非空，把判据的空窗起点清
     * 掉），再摆交接窗按住 HANDOFF_MS。窗的形状就是 poller 侧那两步之间：
     * state 已发布成 PROC_RUNNING、wait 表已摘、还没入 runq。 */
    for (int round = 0; round < 3; round++) {
        atomic_store(&entry->state, PROC_WAIT_IO);
        vm_wait_register(vm, entry);
        wake_storm(vm, c->decoy_pid, 20);
        atomic_store(&entry->state, PROC_RUNNING);
        vm_wait_unregister(vm, entry);
        wake_storm(vm, c->decoy_pid, HANDOFF_MS);
    }
    /* 收尾：挂回去（判据看到「有挂起者」），再保持 300 ms 才请停。
     * 100 ms 的采样间隔内，任何一路从交接窗带空窗起点过来的 worker 都会
     * 先采到 wait 表非空、把起点清掉；否则 stop 抢在采样前置位，末尾会误报。 */
    atomic_store(&entry->state, PROC_WAIT_IO);
    vm_wait_register(vm, entry);
    usleep(300 * 1000);
    vm_request_stop(vm);
    return NULL;
}

/* 子进程里跑一个场景（vm_run 要占住本线程当 worker 池成员）。 */
static int scenario_child(int mode) {
    VM *vm = vm_new();
    if (vm == NULL)
        return 90;
    vm->nworkers = NWORKERS;
    Proc *entry = proc_new(vm);
    Proc *decoy = proc_new(vm);
    if (entry == NULL || decoy == NULL)
        return 92;
    /* 哑元只为了让 runq_enqueue 有东西可推：PROC_DEAD 的行不会被 worker 认领
     * 去跑（worker 只跑 PROC_RUNNING），也不进 poller 的快照/过期扫描。 */
    atomic_store(&decoy->state, PROC_DEAD);
    /* 开场就把 entry 挂在 wait 表里：判据的起点在池子起来前就是非空。 */
    atomic_store(&entry->state, PROC_WAIT_IO);
    vm_wait_register(vm, entry);

    Ctx c;
    c.vm = vm;
    c.entry = entry;
    c.decoy_pid = decoy->pid;
    c.mode = mode;
    pthread_t th;
    if (pthread_create(&th, NULL, scenario, &c) != 0)
        return 91;
    vm_run(vm, entry); /* 本线程也是池成员；直到 scenario 请求停才收场 */
    pthread_join(th, NULL);
    vm_free(vm);
    return 0;
}

/* fork 出隔离子进程跑场景，stderr 归父进程读（fatal 落这儿）。
 * 返回 1 = 符合期望（want_deadlock 决定期望），0 = 不符。 */
static int run_child(int mode, int want_deadlock) {
    int fds[2];
    if (pipe(fds) != 0) {
        printf("FAIL pipe\n");
        return 0;
    }
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        printf("FAIL fork\n");
        return 0;
    }
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], 2);
        close(fds[1]);
        _exit(scenario_child(mode));
    }
    close(fds[1]);
    char buf[4096];
    size_t len = 0;
    ssize_t n;
    while ((n = read(fds[0], buf + len, sizeof buf - 1 - len)) > 0)
        len += (size_t)n;
    close(fds[0]);
    buf[len] = '\0';
    int status = 0;
    waitpid(pid, &status, 0);
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    int reported = strstr(buf, "deadlock:") != NULL;
    const char *name = mode == 0 ? "handoff-window" : "true-deadlock";
    if (want_deadlock) {
        /* 判据必须开火：stderr 里有 "deadlock:" 且**非零**退出。只断非零不断具体
         * 的 1 —— fatal 在原生构建是 exit(1)，san 构建的出口由运行时接管，退出
         * 形态不是本用例要盯的东西。 */
        if (code == 0 || !reported) {
            printf("FAIL %s: 真死锁没被报出来 (exit=%d reported=%d stderr=%s)\n", name, code,
                   reported, buf);
            return 0;
        }
        return 1;
    }
    if (code != 0 || reported) {
        printf("FAIL %s: 交接窗被当成死锁 (exit=%d reported=%d stderr=%s)\n", name, code, reported,
               buf);
        return 0;
    }
    return 1;
}

int main(void) {
    int bad = 0;
    if (!run_child(0, 0)) /* 交接窗：不许报 deadlock */
        bad++;
    if (!run_child(1, 1)) /* 真死锁：必须报 deadlock 且非零退出 */
        bad++;
    if (bad != 0)
        return 1;
    printf("deadlock-report ok\n");
    return 0;
}