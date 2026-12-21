/* 名字表「不涨」的直证（docs/inspect-design.md §7-10，§6 场景 11 的末句）。
 *
 * TA 侧看不到表本身：proc.list 只露名字串、不露条目，2000 轮「起名 + 死亡」
 * 也造不出「表长 / 表容量」这个观测量。这里直接调名字表三个入口，外加读
 * vm->proc_names_count / vm->proc_names_cap：
 *   1) 覆盖：同一个活 pid 重复命名只动那一条（旧串换掉），表长不动；
 *   2) 截断：> VM_PROC_NAME_MAX 的串截到上限，不报错；
 *   3) 幽灵 pid（槽是 NULL / pid 越界）→ -1，且绝不新建条目（否则白发胖表）；
 *   4) 死亡即删：2000 轮「起名 → proc_die」之后表长回 0、容量不涨。名字表是
 *      pid 开放寻址哈希：初始 cap 16、负载 0.7 才翻倍，≤2 条名字时 cap 停 16；
 *   5) 唯一的命名 actor 死后，整张表还回去（count=0、cap=0、指针 NULL），
 *      之后再起名又能照常用；
 *   6) 别人的条目被删时（开放寻址的前移删除）不许碰活着那位仍然挂着的名字。
 *
 * 判据全是返回值与 vm->proc_names_* 这几个观测量，不依赖环境与线程时序
 * （本文件是单线程直调，没有 worker 池）。
 *
 * Build（仓库根，目标由 Makefile 的 INSPECT_CTESTS 按当前变体建；
 * run_inspect_tests.sh 只负责跑）:
 *   make build/scenarios_test$(MOD_SUFFIX)
 *
 * Expect: exit 0 + "names-table ok"（任一判据不符 → exit 1 + 明细）。
 */
#include "ta.h"
#include <stdio.h>
#include <string.h>

static int g_bad = 0;

static void check(const char *what, long long got, long long want) {
    if (got != want) {
        printf("FAIL %s: got %lld want %lld\n", what, got, want);
        g_bad++;
    }
}

/* 一串 n 个 'x' 的名字（够长就越过 VM_PROC_NAME_MAX，用来看截断）。 */
static void fill_x(char *buf, int n) {
    memset(buf, 'x', (size_t)n);
    buf[n] = '\0';
}

/* 新建一个自带空 arena 的 proc：proc_die 里的 DOWN 广播要 proc_reserve_heap，
 * 而零字节 arena 上去调 proc_arena_grow 是直接 abort（"arena 0 KiB"）——
 * 真实进程一定是在有一段 arena 的状态下死的，这里照那个前提造。
 * arena 归 p 所有（proc_die 会 free(p->mem)），所以每轮都得新分配一份。 */
static Proc *new_proc_with_heap(VM *vm) {
    Proc *p = proc_new(vm);
    uint8_t *mem = calloc(1, TA_PROC_HEAP0);
    if (mem == NULL) {
        printf("FAIL calloc arena\n");
        g_bad++;
        return p; /* 空 arena：后面的判据仍会跑完，只是这一轮不算数 */
    }
    proc_set_mem(p, mem, TA_PROC_HEAP0);
    return p;
}

int main(void) {
    VM *vm = vm_new();
    if (vm == NULL) {
        printf("FAIL vm_new\n");
        return 1;
    }
    /* 一直活着的那一位：active_procs 永不为 0 ⇒ proc_die 里不会触发
     * vm_request_stop，整个循环是纯单线程记账。它最后也要被 proc_die 掉
     * （§9），所以和 churn 里那位一样得带真 arena：DOWN 广播要在它上面
     * 预留消息空间，零字节 arena 会直接 abort。 */
    Proc *keep = new_proc_with_heap(vm);
    char buf[VM_PROC_NAME_MAX + 64];
    char longname[VM_PROC_NAME_MAX + 16];

    /* 1) 全新 VM + 一位活进程：表是空表，没名字就是没名字。 */
    check("fresh.count", vm->proc_names_count, 0);
    check("fresh.cap", vm->proc_names_cap, 0);
    vm_proc_name_copy(vm, keep->pid, buf);
    check("fresh.copy_empty", buf[0] == '\0', 1);

    /* 2) 起名 → 有一条；重复命名 = 覆盖，表长不动。 */
    check("set.rc", vm_proc_name_set(vm, keep->pid, "alpha", 5), 0);
    check("set.count", vm->proc_names_count, 1);
    check("set.cap", vm->proc_names_cap, 16); /* 懒分配的第一张表 */
    vm_proc_name_copy(vm, keep->pid, buf);
    check("set.name", strcmp(buf, "alpha") == 0, 1);
    check("over.rc", vm_proc_name_set(vm, keep->pid, "beta", 4), 0);
    check("over.count", vm->proc_names_count, 1);
    check("over.cap", vm->proc_names_cap, 16); /* 覆盖不扩容 */
    vm_proc_name_copy(vm, keep->pid, buf);
    check("over.name", strcmp(buf, "beta") == 0, 1);

    /* 3) 超长截断：入参 47 字节，落地正好 VM_PROC_NAME_MAX（32），不报错。 */
    fill_x(longname, VM_PROC_NAME_MAX + 15);
    check("long.rc", vm_proc_name_set(vm, keep->pid, longname, VM_PROC_NAME_MAX + 15), 0);
    check("long.count", vm->proc_names_count, 1);
    check("long.cap", vm->proc_names_cap, 16); /* 截断也不扩容 */
    vm_proc_name_copy(vm, keep->pid, buf);
    check("long.len", (long long)strlen(buf), VM_PROC_NAME_MAX);
    check("long.bytes", memcmp(buf, longname, VM_PROC_NAME_MAX) == 0, 1);

    /* 4) 幽灵 pid：槽空（cap 内但 proc 已不在）、越界（-1 / 远超 cap）三种都
     *    必须 -1 且不新建条目 —— 否则「按 pid 起名」就是给表白送容量。 */
    check("ghost.empty_slot", vm_proc_name_set(vm, vm->procs_cap - 1, "ghost", 5), -1);
    check("ghost.negative", vm_proc_name_set(vm, -1, "ghost", 5), -1);
    check("ghost.beyond", vm_proc_name_set(vm, vm->procs_cap + 7, "ghost", 5), -1);
    check("ghost.count", vm->proc_names_count, 1);

    /* 5) 死亡即删：2000 轮「新建 → 起名 → 死」。每轮之后表长必须回 1（只有
     *    keep 那一条在），容量停在初始 16（同刻最多 2 条，离 0.7 负载还远）——
     *    老实现把名字挂在 proc 槽表以外却不回收，这条循环就是 +2000 条 /
     *    容量一路翻倍。 */
    check("churn.pre_count", vm->proc_names_count, 1);
    int bad_rounds = 0;
    int max_cap = vm->proc_names_cap;
    for (int i = 0; i < 2000; i++) {
        Proc *p = new_proc_with_heap(vm);
        if (vm_proc_name_set(vm, p->pid, "nm", 2) != 0 || vm->proc_names_count != 2)
            bad_rounds++;
        proc_die(vm, p, val_nil());
        if (vm->proc_names_count != 1)
            bad_rounds++;
        /* 死后不留名（崩溃报告/元数据都靠这条：死 pid 的名字必须是空串）。 */
        vm_proc_name_copy(vm, p->pid, buf);
        if (buf[0] != '\0')
            bad_rounds++;
        if (vm->proc_names_cap > max_cap)
            max_cap = vm->proc_names_cap;
    }
    check("churn.rounds", bad_rounds, 0);
    check("churn.count", vm->proc_names_count, 1);
    /* ≤2 条名字时 cap 只该是初始 16，绝不许跟着 2000 轮长。 */
    check("churn.cap", max_cap <= 16, 1);
    check("churn.cap_now", vm->proc_names_cap, 16);

    /* 6) 别人反复被删（哈希表的探测链前移）不许碰 keep 那一条。 */
    vm_proc_name_copy(vm, keep->pid, buf);
    check("keep.name", memcmp(buf, longname, VM_PROC_NAME_MAX) == 0, 1);
    check("keep.count", vm->proc_names_count, 1);

    /* 7) 删掉最后一个后来者，唯一的 keep 条目一个字节都不许动。 */
    Proc *other = new_proc_with_heap(vm);
    check("other.set", vm_proc_name_set(vm, other->pid, "othername", 9), 0);
    check("other.count", vm->proc_names_count, 2);
    proc_die(vm, other, val_nil());
    check("other.dead_count", vm->proc_names_count, 1);
    vm_proc_name_copy(vm, keep->pid, buf);
    check("other.keep_name", memcmp(buf, longname, VM_PROC_NAME_MAX) == 0, 1);
    vm_proc_name_copy(vm, other->pid, buf);
    check("other.dead_copy_empty", buf[0] == '\0', 1);

    /* 8) 表空着也照样答（keep 未命名时起名 → 唯一一条 → 覆盖它）。 */
    check("again.set", vm_proc_name_set(vm, keep->pid, "z", 1), 0);
    check("again.count", vm->proc_names_count, 1);
    vm_proc_name_copy(vm, keep->pid, buf);
    check("again.name", strcmp(buf, "z") == 0, 1);

    /* 9) 最后一个命名 actor 死掉 → 整张表还回去（不命名 = 0 字节）；另留一个
     *    活着的旁观者，免得 proc_die 里 active_procs 归零触发 VM 停机。之后
     *    再给旁观者起名，表要从 cap 16 重新建起来。 */
    Proc *bystander = new_proc_with_heap(vm);
    check("empty.pre_count", vm->proc_names_count, 1);
    proc_die(vm, keep, val_nil());
    check("empty.count", vm->proc_names_count, 0);
    check("empty.cap", vm->proc_names_cap, 0);
    check("empty.ptr", vm->proc_names == NULL, 1);
    vm_proc_name_copy(vm, keep->pid, buf);
    check("empty.copy", buf[0] == '\0', 1);
    check("reuse.set", vm_proc_name_set(vm, bystander->pid, "again", 5), 0);
    check("reuse.count", vm->proc_names_count, 1);
    check("reuse.cap", vm->proc_names_cap, 16);
    vm_proc_name_copy(vm, bystander->pid, buf);
    check("reuse.name", strcmp(buf, "again") == 0, 1);

    vm_free(vm);
    if (g_bad == 0)
        printf("names-table ok\n");
    return g_bad == 0 ? 0 : 1;
}