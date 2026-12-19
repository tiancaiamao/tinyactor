/*
 * api.c — Public C API for TinyActor
 */

#define _DEFAULT_SOURCE /* expose POSIX strdup() under -std=c99 */

#include "ta.h"
#include "ta_inline.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Provided by reader_ta.c (not in ta.h) */
/* reader_ta.c removed — TA parser is the only parser now.
 * These cfunc stubs remain for cfidx stability. */

/* ============================================================
 * Symbol interning
 * ============================================================ */

/* Retire a buffer displaced by append-time growth: the old allocation is
 * kept alive until vm_free. Workers may still dereference previously published
 * pointers (vm->symbols, vm->fn_names) while vm_intern_symbol /
 * vm_append_module grow the shared tables — freeing via realloc would
 * turn those reads into use-after-free (observed as the multi-worker
 * compile flake: hallucinated typecheck errors / differing artifacts). */
static void vm_retire_buf(VM *vm, void *old_buf) {
    if (!old_buf)
        return;
    pthread_mutex_lock(&vm->retired_lock);
    if (vm->retired_count >= vm->retired_cap) {
        int newcap = vm->retired_cap ? vm->retired_cap * 2 : 8;
        void **nr = realloc(vm->retired_bufs, (size_t)newcap * sizeof(void *));
        if (!nr) {
            pthread_mutex_unlock(&vm->retired_lock);
            return; /* keep the old buffer alive by leaking rather than UAF */
        }
        vm->retired_bufs = nr;
        vm->retired_cap = newcap;
    }
    vm->retired_bufs[vm->retired_count++] = old_buf;
    pthread_mutex_unlock(&vm->retired_lock);
}

/* ---- 名字哈希：symbol intern / cfunc 解析共用一份实现 ----
 *
 * 两张表原本都是线性 strcmp 扫描：编译器逐 token intern、每次 CCALL 按
 * 名解析 cfunc，代价 O(名字数 × 调用数)——采样显示占 tavm 跑自举编译
 * 器的 ~95%（旧按名 CCALL 指令同样受害）。开放寻址 + 线性探测，条目存
 * 下标（宿主数组增长时旧数组退役不释放，下标恒稳定）。
 *
 * 两张表只差「下标指向的名字从哪取」（name_at），探测 / 扩容 / 重名语义
 * （先见者胜，与线性扫描 first-match 同语义）只有一份。
 *
 * 并发纪律：sym_index 只在 sym_lock 内被查/改（vm_intern_symbol 是唯一
 * 入口）；cfunc_index 装载期建好（vm_register），运行期只读。哈希增长走
 * 「新建-替换-退役」，旧表在读者手里永不 free。 */

typedef const char *(*NameAt)(VM *vm, int idx);

static const char *sym_name_at(VM *vm, int idx) { return vm->symbols[idx]; }
static const char *cfunc_name_at(VM *vm, int idx) { return vm->cfuncs[idx].name; }

static uint32_t ta_name_hash(const char *s) {
    uint32_t h = 2166136261u; /* FNV-1a */
    while (*s) {
        h ^= (uint8_t)*s++;
        h *= 16777619u;
    }
    return h;
}

/* 返回命中下标，-1 = 无此名（cap 为 0 时不该被调用：调用方走线性扫描） */
static int name_hash_lookup(const NameHash *t, VM *vm, const char *name, uint32_t h, NameAt at) {
    uint32_t mask = (uint32_t)t->cap - 1;
    for (uint32_t i = h & mask;; i = (i + 1) & mask) {
        int32_t e = t->slots[i];
        if (e < 0)
            return -1;
        if (strcmp(at(vm, e), name) == 0)
            return e;
    }
}

/* 全量重建（含 0..count-1）。失败返回 -1，调用方把 cap 归零退化回线性
 * 扫描——正确性不变，只是慢（slots 留着给 vm_free）。 */
static int name_hash_rebuild(VM *vm, NameHash *t, int newcap, int count, NameAt at) {
    int32_t *nh = malloc((size_t)newcap * sizeof(int32_t));
    if (!nh)
        return -1;
    memset(nh, -1, (size_t)newcap * sizeof(int32_t));
    uint32_t mask = (uint32_t)newcap - 1;
    for (int k = 0; k < count; k++) {
        uint32_t i = ta_name_hash(at(vm, k)) & mask;
        while (nh[i] >= 0)
            i = (i + 1) & mask;
        nh[i] = k;
    }
    int32_t *old = t->slots;
    t->slots = nh;
    t->cap = newcap;
    if (old)
        vm_retire_buf(vm, old); /* 读者手里可能还持有旧表，退役不 free */
    return 0;
}

/* 追加下标 idx（宿主数组里 count 个名字已就绪，含 idx）。载荷到 0.7 先
 * 全量重建（重建已含 idx，不必再插）。OOM 返回 -1（表被清零）。 */
static int name_hash_insert(VM *vm, NameHash *t, int idx, int count, NameAt at) {
    if (t->cap == 0 || count * 10 >= t->cap * 7) {
        if (name_hash_rebuild(vm, t, t->cap ? t->cap * 2 : 256, count, at) < 0) {
            t->cap = 0;
            return -1;
        }
        return 0;
    }
    uint32_t mask = (uint32_t)t->cap - 1;
    uint32_t i = ta_name_hash(at(vm, idx)) & mask;
    while (t->slots[i] >= 0) {
        if (strcmp(at(vm, t->slots[i]), at(vm, idx)) == 0)
            return 0; /* 重名：先见者胜 */
        i = (i + 1) & mask;
    }
    t->slots[i] = idx;
    return 0;
}

int vm_intern_symbol(VM *vm, const char *name) {
    /* Called from worker threads at runtime (str.to_sym, C modules, DOWN
     * messages) — the table is shared VM state, so intern under lock.
     * Without this, concurrent interns return colliding symbol ids or
     * read the table mid-realloc (source of nondeterministic compile
     * corruption under multi-worker builds). */
    pthread_mutex_lock(&vm->sym_lock);
    uint32_t h = ta_name_hash(name);
    if (vm->sym_index.cap > 0) {
        int hit = name_hash_lookup(&vm->sym_index, vm, name, h, sym_name_at);
        if (hit >= 0) {
            pthread_mutex_unlock(&vm->sym_lock);
            return hit;
        }
    } else {
        /* 哈希建表失败（OOM）的退化路径：线性扫描 */
        for (int i = 0; i < vm->sym_count; i++) {
            if (strcmp(vm->symbols[i], name) == 0) {
                pthread_mutex_unlock(&vm->sym_lock);
                return i;
            }
        }
    }
    if (vm->sym_count >= vm->sym_cap) {
        /* malloc+copy, NOT realloc: realloc frees the old index array,
         * yanking it from under concurrent readers that still hold
         * vm->symbols. Retiring keeps the old array alive until vm_free. */
        int newcap = vm->sym_cap ? vm->sym_cap * 2 : 16;
        char **ns = malloc((size_t)newcap * sizeof(char *));
        if (!ns) {
            pthread_mutex_unlock(&vm->sym_lock);
            return -1;
        }
        memcpy(ns, vm->symbols, (size_t)vm->sym_count * sizeof(char *));
        vm_retire_buf(vm, vm->symbols);
        vm->symbols = ns;
        vm->sym_cap = newcap;
    }
    vm->symbols[vm->sym_count] = strdup(name);
    int idx = vm->sym_count++;
    name_hash_insert(vm, &vm->sym_index, idx, vm->sym_count, sym_name_at);
    pthread_mutex_unlock(&vm->sym_lock);
    return idx;
}

/* 读符号名——符号表的唯一读入口（见 ta.h 的声明）。
 * 锁内取 (symbols, sym_count)：两者是独立的两块内存，无锁读会把扩容前
 * 的旧数组和扩容后的新计数拼在一起，读到已退役数组之外。名字串本身
 * strdup 后不再移动/释放（vm_free 才释放），解锁后指针仍有效。 */
const char *vm_symbol_name(VM *vm, uint32_t idx) {
    pthread_mutex_lock(&vm->sym_lock);
    const char *name = (idx < (uint32_t)vm->sym_count) ? vm->symbols[idx] : NULL;
    pthread_mutex_unlock(&vm->sym_lock);
    return name;
}

/* ============================================================
 * VM lifecycle
 * ============================================================ */

/* Process-table cap. Defaults to MAX_PROCS; TA_MAX_PROCS overrides it so
 * tests can exercise proc_new's exhaustion guard with a tiny table. Invalid
 * or out-of-range values are ignored (never silently truncate the table). */
static int ta_max_procs_env(void) {
    const char *s = getenv("TA_MAX_PROCS");
    if (s && *s) {
        char *end = NULL;
        errno = 0;
        long v = strtol(s, &end, 10);
        if (errno == 0 && end != s && *end == '\0' && v >= 2 && v <= MAX_PROCS)
            return (int)v;
    }
    return MAX_PROCS;
}

static Val cfunc_print(VM *vm, Proc *p, Val *args, int nargs);
static Val cfunc_not(VM *vm, Proc *p, Val *args, int nargs);

/* ============================================================
 * actor 元数据：名字表 + 槽分页 + 单 proc 快照
 * （ta.h 的声明、docs/inspect-design.md §5.2/§5.4/§5.5/§7-10）
 *
 * 都在 VM 层、加锁在内：调用方（服务线程 / TA cfunc）拿到的只是普通 C 结构
 * 或 C 串，不需要知道任何锁 —— 这样 lib 侧就不可能自己拼出一套错的锁序。
 * ============================================================ */

/* 名字表 = pid 索引的开放寻址表（线性探测，空槽 name == NULL，cap 是 2 的幂）。
 * 旧形状（线性扫只有已命名项）是 O(actors × 已命名个数)：vm_proc_meta 每个 actor
 * 都查名（§6-19）。键 int 值变长串，槽本来就存 {pid, char*}，别再多套一层下标表。 */
static uint32_t proc_name_hash(int pid) {
    return (uint32_t)pid * 2654435761u; /* pid 是连续小整数：取模会全挤在一起 */
}

/* 命中 → 条目下标，未命中 → 插入槽，cap == 0 → -1。满载封 0.7 所以探测必停；
 * pid 0 也是合法 key，空槽只能按 name == NULL 判。 */
static int proc_name_slot(VM *vm, int pid) {
    if (vm->proc_names_cap == 0)
        return -1;
    int mask = vm->proc_names_cap - 1;
    int i = (int)(proc_name_hash(pid) & (uint32_t)mask);
    while (vm->proc_names[i].name != NULL && vm->proc_names[i].pid != pid)
        i = (i + 1) & mask;
    return i;
}

/* 重建：旧条目搬进 cap 个槽的新表（串不复制不释放）。失败 → -1，旧表不动。 */
static int proc_name_rehash(VM *vm, int cap) {
    ProcName *ns = calloc((size_t)cap, sizeof *ns);
    if (ns == NULL)
        return -1;
    int mask = cap - 1;
    for (int j = 0; j < vm->proc_names_cap; j++) {
        if (vm->proc_names[j].name == NULL)
            continue;
        int k = (int)(proc_name_hash(vm->proc_names[j].pid) & (uint32_t)mask);
        while (ns[k].name != NULL)
            k = (k + 1) & mask;
        ns[k] = vm->proc_names[j];
    }
    free(vm->proc_names); /* 只还数组：串已经归新表了 */
    vm->proc_names = ns;
    vm->proc_names_cap = cap;
    return 0;
}

int vm_proc_name_set(VM *vm, int pid, const char *s, int len) {
    if (!s || len < 0)
        return -1;
    if (len > VM_PROC_NAME_MAX)
        len = VM_PROC_NAME_MAX; /* 超长截断，不报错（§7-10） */
    char *copy = malloc((size_t)len + 1);
    if (!copy)
        return -1;
    memcpy(copy, s, (size_t)len);
    copy[len] = '\0';

    pthread_mutex_lock(&vm->procs_lock);
    /* 没有这个槽就没有名字可挂：所有命令都按槽回答，给幽灵 pid 建条目只会
     * 让表白涨（§7-10 的「无此 pid → -1 静默忽略」）。 */
    if (pid < 0 || pid >= vm->procs_cap || vm->procs[pid] == NULL) {
        pthread_mutex_unlock(&vm->procs_lock);
        free(copy);
        return -1;
    }
    int i = proc_name_slot(vm, pid);
    if (i >= 0 && vm->proc_names[i].name != NULL) {
        free(vm->proc_names[i].name); /* 重复命名 = 覆盖，旧串立刻还掉 */
        vm->proc_names[i].name = copy;
        pthread_mutex_unlock(&vm->procs_lock);
        return 0;
    }
    /* 新条目：负载到 0.7 就翻倍；翻不动就先不记，不值得为名字把调用方弄死。 */
    if ((vm->proc_names_count + 1) * 10 > vm->proc_names_cap * 7) {
        int cap = vm->proc_names_cap ? vm->proc_names_cap * 2 : 16;
        if (proc_name_rehash(vm, cap) != 0) {
            pthread_mutex_unlock(&vm->procs_lock);
            free(copy);
            return -1;
        }
        i = proc_name_slot(vm, pid);
    }
    vm->proc_names[i].pid = pid;
    vm->proc_names[i].name = copy;
    vm->proc_names_count++;
    pthread_mutex_unlock(&vm->procs_lock);
    return 0;
}

static const char *vm_proc_name_get(VM *vm, int pid) {
    /* 不加锁：调用方必须已持 procs_lock，指针只在那段临界区里有效（表会重建）。 */
    int i = proc_name_slot(vm, pid);
    return i >= 0 ? vm->proc_names[i].name : NULL; /* 未命中时槽里就是 NULL */
}

void vm_proc_name_clear(VM *vm, int pid) {
    /* 不加锁：**调用方必须已持 procs_lock**（proc_die 清槽那段临界区里调）。 */
    int hole = proc_name_slot(vm, pid);
    if (hole < 0 || vm->proc_names[hole].name == NULL)
        return;
    free(vm->proc_names[hole].name);
    /* 前移删除：置空会斩断探测链（后面的条目正是撞上本槽才停下的），一个个挪回来。 */
    int mask = vm->proc_names_cap - 1;
    for (int j = (hole + 1) & mask; vm->proc_names[j].name != NULL; j = (j + 1) & mask) {
        int home = (int)(proc_name_hash(vm->proc_names[j].pid) & (uint32_t)mask);
        if (((j - home) & mask) >= ((j - hole) & mask)) {
            vm->proc_names[hole] = vm->proc_names[j];
            hole = j;
        }
    }
    vm->proc_names[hole].name = NULL; /* 空槽的判据只有 name == NULL */
    vm->proc_names_count--;
    /* 最后一个名字也走了就把数组还回去：「不命名 = 0 字节」对命名过、后来全死光
     * 的长跑进程也得成立。 */
    if (vm->proc_names_count == 0) {
        free(vm->proc_names);
        vm->proc_names = NULL;
        vm->proc_names_cap = 0;
    }
}

void vm_proc_name_copy(VM *vm, int pid, char *out) {
    out[0] = '\0';
    pthread_mutex_lock(&vm->procs_lock);
    const char *nm = vm_proc_name_get(vm, pid);
    if (nm)
        snprintf(out, VM_PROC_NAME_MAX + 1, "%s", nm);
    pthread_mutex_unlock(&vm->procs_lock);
}

int vm_proc_scan(VM *vm, int offset, int max, int *out_pids, int *out_next) {
    if (out_next)
        *out_next = -1;
    if (max <= 0 || offset < 0)
        return 0;
    if (max > VM_PROC_SCAN_BATCH)
        max = VM_PROC_SCAN_BATCH;
    int n = 0;
    int idx = offset;
    /* 一批 ≤64 槽一个临界区（§5.4 的锁粒度纪律）：拷出去的是 pid（= 槽下标），
     * 不是 Proc* —— 出锁之后那个 Proc 就可能被清槽并 free。一次调用就只扫这
     * 一批：填不满 max 时游标照走（out_next = 批尾），翻页是调用方的事。 */
    pthread_mutex_lock(&vm->procs_lock);
    int end = idx + VM_PROC_SCAN_BATCH;
    if (end > vm->procs_cap)
        end = vm->procs_cap;
    while (idx < end && n < max) {
        if (vm->procs[idx] != NULL)
            out_pids[n++] = idx; /* 槽非 NULL 就列，state 可以是 dead */
        idx++;
    }
    pthread_mutex_unlock(&vm->procs_lock);
    if (out_next)
        *out_next = (n < max && idx >= vm->procs_cap) ? -1 : idx;
    return n;
}

int vm_proc_meta(VM *vm, int pid, ProcMeta *out) {
    memset(out, 0, sizeof *out);
    if (!vm || pid < 0 || pid >= vm->procs_cap)
        return 0;
    out->pid = pid;
    out->wait_fd = -1;
    out->wait_deadline_ms = -1;
    out->recv_deadline_ms = -1;

    /* 一个临界区到底：以前是「查表取 Proc* → 放锁 → 重新取锁复核槽位」，
     * 一个 actor 两对 procs_lock/wait_lock（1M 扫描里就是 400 万对）。
     * 「持 procs_lock 且槽 == p」就是 DEAD 行的 pin（§5.4-2）：proc_die 在
     * 这把锁下清槽，而 free(p->mem) 与 mem_size/heap_ptr/gc_pending 的重写
     * 都在清槽之后 ⇒ 整个临界区排在清槽之前，那几笔写碰不到我们。 */
    pthread_mutex_lock(&vm->procs_lock);
    Proc *p = vm->procs[pid];
    if (!p) {
        pthread_mutex_unlock(&vm->procs_lock);
        return 0;
    }

    pthread_mutex_lock(&p->mbox_lock);
    /* 同锁内复核 state：WAIT_RECV 的 pin 正是「持 mbox_lock 且
     * state == WAIT_RECV」（两条唤醒路都要这把锁），复核通过后 sp /
     * mem_size / heap_ptr / gc_* 都静止。mbox_count 是普通 int，本来就只能
     * 在这把锁下读（§7-8）。 */
    int st = atomic_load(&p->state);
    out->state = st;
    out->mbox_count = p->mbox_count;
    if (st == PROC_WAIT_RECV || st == PROC_DEAD) {
        out->has_heap = 1;
        out->arena = p->mem_size;
        out->heap_used = p->heap_ptr;
        out->gc_trigger = p->gc_trigger;
        out->gc_pending = (int)p->gc_pending;
        out->stack_depth = -p->sp; /* 已发布的栈深（Val 槽数）；帧要走栈 */
    }
    pthread_mutex_unlock(&p->mbox_lock);

    /* wait_fd 只有 WAIT_IO 才有值，所以只有 WAIT_IO 才付这把锁。在
     * procs_lock 里取 wait_lock 是**已有的正向边**：proc_die（scheduler.c:661）
     * 持 procs_lock 投 DOWN → mbox_deliver → vm_wait_unregister 就在取它
     * （§5.4：procs_lock → mbox_lock → wait_lock）。禁的是反向边
     * wait_lock → procs_lock/mbox_lock；上一个设计为了躲它才「先单独持
     * wait_lock、放掉、再取 procs_lock」，代价是每 actor 多两对锁。
     * 复核 state == PROC_WAIT_IO 才读：三条唤醒路都在 wait_lock 下翻 RUNNING
     * ⇒ 复核通过就没人正在写它；owner 的 vm_watch_fd 在 vm_wait_register 取
     * wait_lock 之前 ⇒ 有 hb 边。 */
    if (st == PROC_WAIT_IO) {
        pthread_mutex_lock(&vm->wait_lock);
        if (atomic_load(&p->state) == PROC_WAIT_IO && p->wait_fd >= 0) {
            out->wait_fd = p->wait_fd;
            out->has_wait_fd = 1;
        }
        pthread_mutex_unlock(&vm->wait_lock);
    }

    out->claimed = atomic_load(&p->owner) != 0;
    out->mbox_bytes = atomic_load(&p->mbox_bytes);
    out->wait_deadline_ms = atomic_load(&p->wait_deadline_ms);
    out->recv_deadline_ms = atomic_load(&p->recv_deadline_ms);

    /* watchers 只能在这段 procs_lock 里拷：watcher_add 的契约是调用方持它，
     * 里面的 realloc 在锁外读就是 UAF。上限 32 条，超出的只报 truncated。 */
    int wc = p->watcher_count;
    if (wc < 0)
        wc = 0;
    out->watchers_truncated = wc > VM_PROC_WATCHERS_MAX;
    if (wc > VM_PROC_WATCHERS_MAX)
        wc = VM_PROC_WATCHERS_MAX;
    if (wc > 0 && p->watchers) {
        for (int i = 0; i < wc; i++)
            out->watchers[i] = p->watchers[i];
    }
    out->watcher_count = wc;

    /* 名字：裸指针出不了这个临界区（表会 realloc），拷进调用方的缓冲。 */
    const char *nm = vm_proc_name_get(vm, pid);
    if (nm)
        snprintf(out->name, sizeof out->name, "%s", nm);
    pthread_mutex_unlock(&vm->procs_lock);
    return 1;
}

/* 走栈本体：只在已经 pin 住时才调（WAIT_RECV 持 mbox_lock 复核通过 / DEAD 在
 * procs_lock 下且槽 == p）。缓冲多给一格：只有 n == MAX+1 才说明确实还有第 65
 * 帧 —— 正好 64 层的栈不该被误报成 truncated。 */
static void proc_stack_walk(VM *vm, const Proc *p, ProcStack *out) {
    /* 没装钩子（v1 镜像，§7-3）或 proc_new 的中间态 mem == NULL（§7-1，照
     * prof_collect 的判空）：没有帧可走，exact 留在 0，别假装是一条空栈。 */
    if (!vm->walk_stack || !p->mem)
        return;
    int tmp[VM_PROC_STACK_MAX + 1];
    int n = vm_walk_stack(vm, p, tmp, VM_PROC_STACK_MAX + 1);
    if (n < 0)
        n = 0;
    out->exact = 1;
    out->truncated = n > VM_PROC_STACK_MAX;
    if (n > VM_PROC_STACK_MAX)
        n = VM_PROC_STACK_MAX;
    out->depth = n;
    for (int i = 0; i < n; i++)
        out->frames[i] = tmp[i];
}

int vm_proc_stack(VM *vm, int pid, ProcStack *out) {
    memset(out, 0, sizeof *out);
    if (!vm || pid < 0 || pid >= vm->procs_cap)
        return 0;
    out->pid = pid;

    /* 「读槽指针 → 定状态 → 走栈」必须在同一个 procs_lock 临界区里（§5.4）：
     * 放锁之后这个 Proc 就可能被清槽并 free，指针不能带出去。 */
    pthread_mutex_lock(&vm->procs_lock);
    Proc *p = vm->procs[pid];
    if (!p) {
        pthread_mutex_unlock(&vm->procs_lock);
        return 0;
    }
    int st = atomic_load(&p->state);
    out->state = st;
    if (st == PROC_WAIT_RECV) {
        /* WAIT_RECV 的 pin = 持 p->mbox_lock 且复核 state == WAIT_RECV：两条
         * 唤醒路（mbox_deliver 投递 / recv_after 超时到期）都持这把锁翻
         * RUNNING ⇒ 复核通过后没有 owner，也就没人做 GC / oom / free，
         * sp/pc/base/mem 静止。procs_lock → mbox_lock 是既有边（proc_die），
         * 不是新锁序。 */
        pthread_mutex_lock(&p->mbox_lock);
        st = atomic_load(&p->state);
        if (st == PROC_WAIT_RECV)
            proc_stack_walk(vm, p, out);
        else
            out->state = st; /* 两核之间被唤醒：降级成 exact=0，不读半截 */
        pthread_mutex_unlock(&p->mbox_lock);
    } else if (st == PROC_DEAD) {
        /* DEAD 行的 pin = 「持 procs_lock 且槽 == p」（§5.4-2）：proc_die 在这
         * 把锁下清槽、且早于 free(p->mem) ⇒ 本临界区整个排在清槽之前。死者没
         * 有 owner，不拿 mbox_lock。 */
        proc_stack_walk(vm, p, out);
    }
    /* WAIT_IO / RUNNING：不读栈（§5.3）—— exact 保持 0、depth 0，state 给真值。 */
    pthread_mutex_unlock(&vm->procs_lock);
    return 1;
}

/* 走堆本体：只在已经 pin 住时才调（WAIT_RECV 持 mbox_lock 复核通过 / DEAD 在
 * procs_lock 下且槽 == p）—— 与 proc_stack_walk 同一个前提。预算写死在这里
 * （§5.8）：看一眼堆不许把别人的 mbox_lock 攒几百毫秒。
 * proc_new 的中间态 mem == NULL（§7-1）：没堆可走，exact 留在 0，别假装
 * 「这个 actor 一个对象都没有」。 */
#define VM_PROC_HEAP_MAX_OBJS 200000
#define VM_PROC_HEAP_MAX_BYTES (8 * 1024 * 1024)
static void proc_heap_walk(const Proc *p, ProcHeap *out) {
    if (!p->mem)
        return;
    int trunc = 0;
    out->top_count = heap_walk_hist(p, out->by_type, VM_PROC_HEAP_TOP_MAX, out->top,
                                    VM_PROC_HEAP_MAX_OBJS, VM_PROC_HEAP_MAX_BYTES, &trunc);
    out->exact = 1;
    out->truncated = trunc;
}

int vm_proc_heap(VM *vm, int pid, ProcHeap *out) {
    memset(out, 0, sizeof *out);
    if (!vm || pid < 0 || pid >= vm->procs_cap)
        return 0;
    out->pid = pid;

    /* pin 与 vm_proc_stack 逐个相同（§5.3）：「读槽指针 → 定状态 → 走堆」在
     * 同一个 procs_lock 临界区里，放锁之后这个 Proc 就可能被清槽并 free。 */
    pthread_mutex_lock(&vm->procs_lock);
    Proc *p = vm->procs[pid];
    if (!p) {
        pthread_mutex_unlock(&vm->procs_lock);
        return 0;
    }
    int st = atomic_load(&p->state);
    out->state = st;
    if (st == PROC_WAIT_RECV) {
        /* WAIT_RECV 的 pin = 持 p->mbox_lock 且复核 state == WAIT_RECV：两条
         * 唤醒路都持这把锁翻 RUNNING ⇒ 复核通过后没有 owner，也就没人做
         * GC / oom / free，arena 静止且完整（gc_heap_report 的前提）。
         * 持 mbox_lock 期间只做纯读走堆 —— 不分配、不 IO、不写 socket。 */
        pthread_mutex_lock(&p->mbox_lock);
        st = atomic_load(&p->state);
        if (st == PROC_WAIT_RECV)
            proc_heap_walk(p, out);
        else
            out->state = st; /* 两核之间被唤醒：降级成 exact=0，不读半截 */
        pthread_mutex_unlock(&p->mbox_lock);
    } else if (st == PROC_DEAD) {
        /* DEAD 行的 pin = 「持 procs_lock 且槽 == p」（§5.4-2）：proc_die 在这
         * 把锁下清槽、且早于 free(p->mem)。死者没有 owner，不拿 mbox_lock。 */
        proc_heap_walk(p, out);
    }
    /* WAIT_IO / RUNNING：不读堆（§5.3）—— exact 保持 0、桶与 top 全 0。 */
    pthread_mutex_unlock(&vm->procs_lock);
    return 1;
}

void vm_stats(VM *vm, VmStats *out) {
    memset(out, 0, sizeof *out);
    if (!vm)
        return;
    /* procs_count 是普通 int：写者（spawn 加一 / proc_die 清槽减一）都在
     * procs_lock 下 ⇒ 只有在这把锁里读才不是裸读写（§5.5）。 */
    pthread_mutex_lock(&vm->procs_lock);
    out->procs_count = vm->procs_count;
    pthread_mutex_unlock(&vm->procs_lock);
    /* procs_cap / nworkers 建完不变；其余是原子。 */
    out->procs_cap = vm->procs_cap;
    out->nworkers = vm->nworkers;
    out->active_procs = atomic_load(&vm->active_procs);
    out->busy_workers = atomic_load(&vm->busy_workers);
    out->rq_count = atomic_load(&vm->rq_count);
    out->wait_count = atomic_load(&vm->wait_count);
}

/* ============================================================
 * 'oom 报告缓冲（§5.8）—— 只留最近一份
 *
 * 写点只有一个（proc_oom_finish：reset 一次，crash 与 gc 两段文本各
 * append 一次），读点只有内省模块。'oom 路径不是热路径，所以这里的锁与
 * 拷贝不用计较；热路径（TICK / 分配器 / GC）一次都不碰它。
 * ============================================================ */
typedef struct {
    int len;       /* text 里已存的字节数（从 0 起连续，不一定以 NUL 结尾） */
    int truncated; /* 满了：后面再来的文本一律不要，只留一个完整的行前缀 */
    int64_t ts_ms; /* 这次 'oom 的墙上钟；0 = 还没有发生过 */
    char text[TA_OOM_REPORT_MAX];
} OomReport;

VM *vm_new(void) {
    VM *vm = calloc(1, sizeof(VM));

    /* Run queue */
    vm->rq_cap = 256;
    vm->runq = malloc(vm->rq_cap * sizeof(int));
    vm->rq_head = 0;
    vm->rq_tail = 0;
    atomic_init(&vm->rq_count, 0);
    vm->rq_waiters = 0;
    pthread_mutex_init(&vm->rq_lock, NULL);
    pthread_cond_init(&vm->rq_cond, NULL);
    pthread_mutex_init(&vm->procs_lock, NULL);
    pthread_mutex_init(&vm->wait_lock, NULL);
    pthread_cond_init(&vm->defer_close_cv, NULL);
    pthread_mutex_init(&vm->sym_lock, NULL);
    pthread_mutex_init(&vm->retired_lock, NULL);
    /* 'oom 报告缓冲（§5.8）：calloc 出来的 VM 不能自带一把能用的 mutex ——
     * 全零 mutex 在 macOS 上 lock 是 UB（PTHREAD_MUTEX_INITIALIZER 不是全零）。 */
    pthread_mutex_init(&vm->oom_mutex, NULL);
    vm->oom_report = calloc(1, sizeof(OomReport));

    /* Process table — pre-allocated to the cap (TA_MAX_PROCS or MAX_PROCS).
     * Slots are only ever indexed by pid; see proc_new. */
    vm->procs_cap = ta_max_procs_env();
    vm->procs = calloc(vm->procs_cap, sizeof(Proc *));
    vm->procs_count = 0;
    /* 名字表（proc_names/count/cap）随上面的 calloc 归零 = 空表：它按需增长，
     * 没有要预先分配的东西（§7-10 明确不许 calloc(procs_cap, …)）。 */
    atomic_init(&vm->next_pid, 0);
    atomic_init(&vm->next_ref, 0);
    atomic_init(&vm->active_procs, 0);
    atomic_init(&vm->recv_armed, 0);
    atomic_init(&vm->wait_count, 0);

    /* Threading */
    atomic_init(&vm->stop, 0);
    atomic_init(&vm->busy_workers, 0);
    atomic_init(&vm->drain, 0);
    /* Worker 池默认 1 是库形态的保守初值：VM 自己不读进程环境，并行度由宿主
     * 定（main.c 的 host_nworkers：CLI 宿主默认机器在线核数，NWORKERS 可覆盖；
     * 嵌入式宿主自行决定是否改这个初值）。 */
    vm->nworkers = 1;
    vm->wake_pipe_r = -1;
    vm->wake_pipe_w = -1;
    atomic_init(&vm->prof_live_armed, 0);
    atomic_init(&vm->prof_dump_req, 0);
    /* 分配采样的两个新字段：0 = 关 / 0 = 无请求（§5.8.1、§5.6） */
    atomic_init(&vm->alloc_prof_shift, 0);
    atomic_init(&vm->inspect_prof_req, (uintptr_t)0);
    atomic_init(&vm->main_dead, 0);
    atomic_init(&vm->main_crashed, 0);
    atomic_init(&vm->entry_done, 0);
    atomic_init(&vm->threads_join_done, 0);
    atomic_init(&vm->workers_done_mask, 0);
    atomic_init(&vm->exiting_mask, 0);
    atomic_init(&vm->exiting, 0);
    /* 退出漏斗的主线程身份：vm_new 只在宿主主线程调用（native 一轮、wasm
     * 重入都是同一条线程），出生时烙定，之后只读。 */
    vm->main_tid = pthread_self();
    vm->io_thread_started = 0;
    vm->workers_created = 0;
    vm->main_pid = -1;
    trace_init(vm);

    /* Symbol table — pre-intern all language keywords and builtins */
    vm->sym_cap = 128;
    vm->symbols = malloc(vm->sym_cap * sizeof(char *));
    vm->sym_count = 0;

    static const char *const keywords[] = {"quote",   "define", "lambda", "if",    "begin", "let",
                                           "letrec",  "match",  "spawn",  "send",  "recv",  "self",
                                           "monitor", "cons",   "car",    "cdr",   "+",     "-",
                                           "*",       "/",      "%",      "=",     "!=",    "<",
                                           "<=",      ">",      ">=",     "null?", "cons?", "int?",
                                           "string?", "bytes?", "pid?",   "print", "true",  "false",
                                           "nil",     "_",      "and",    "or",    "not",   "set!",
                                           NULL};
    for (int i = 0; keywords[i]; i++)
        vm_intern_symbol(vm, keywords[i]);

    /* print is a first-class builtin registered as a cfunc: compile.ta's
     * bare_cfunc compiles (print x) as an ordinary module-cfunc call
     * (op_global + LOP_CALL, run via do_ccall's TAG_NATIVE path in vm.c). */
    vm_register(vm, "print", cfunc_print, 1);

    /* not: boolean negation as a first-class cfunc, same resolution path as
     * print (issue #586): the `!e` sugar desugars to the bare call (not e),
     * so `!` needs no import. Typecheck pins not : Bool -> Bool; a non-Bool
     * value is only reachable through dynamic boundaries, where negation by
     * truthiness (val_is_true) is the well-defined total reading — the same
     * strictness convention as the lazy C modules' typed-but-total cfuncs. */
    vm_register(vm, "not", cfunc_not, 1);

    return vm;
}

void vm_free(VM *vm) {
    if (!vm)
        return;
    /* 先停内省服务线程（会读 vm 字段），再拆 prof/trace；钩子幂等，
     * CLI 路径已经调过的话这里是 no-op。 */
    if (vm->inspect_stop_hook)
        vm->inspect_stop_hook(vm);
    /* 没被 worker 认领的 prof.start 请求（服务线程投了就收场了）：exchange
     * 取出再还 —— 认领者持的那份早已不在槽里，所以这里是幂等的，且不必和
     * worker 竞争（线程已 join）。必须在 prof_finish 之前（它可能删掉 ps）。 */
    InspectProfReq *prof_req =
        (InspectProfReq *)(void *)atomic_exchange(&vm->inspect_prof_req, (uintptr_t)0);
    if (prof_req != NULL) {
        free(prof_req->dir);
        free(prof_req);
    }
    prof_finish(vm); /* safety net for embedders that skip the CLI path */
    trace_free(vm);  /* dump（未 dump 过时）+ 释放 ring */

    /* Free procs retired by proc_die: they were removed from procs[] and
     * their free deferred (watcher arrays may be touched by a concurrent
     * monitor builtin call). All threads are joined before this runs. */
    Proc *r = vm->retired;
    while (r) {
        Proc *nx = r->next_retired;
        pthread_mutex_destroy(&r->mbox_lock);
        free(r->watchers);
        free(r->watcher_refs);
        free(r);
        r = nx;
    }
    vm->retired = NULL;

    for (int i = 0; i < vm->procs_cap; i++) {
        Proc *p = vm->procs[i];
        if (!p)
            continue;
        /* 消息里的资源归属是这个（被 teardown 而非正常死亡的）proc，
         * 连同未投递的消息一起还掉（§6.3） */
        mbox_drain(p);
        pthread_mutex_destroy(&p->mbox_lock);
        /* 活堆兑底（§6.3）：同 proc_die，全堆都是垃圾 */
        if (p->mem)
            resource_release_space(p->mem, p->heap_ptr, p->pid, 0);
        free(p->mem);
        free(p->watchers);
        free(p->watcher_refs);
        free(p->gc_to);
        free(p);
    }
    /* 名字表兜底：正常路径上条目已随 proc_die 删掉，剩下的是收场时还活着的
     * actor 的名字。按 cap 扫（不是 count）：中间的空槽 name == NULL，free 无操作。 */
    for (int i = 0; i < vm->proc_names_cap; i++)
        free(vm->proc_names[i].name);
    free(vm->proc_names);
    vm->proc_names = NULL;
    vm->proc_names_count = 0;
    vm->proc_names_cap = 0;
    free(vm->procs);
    pthread_mutex_destroy(&vm->rq_lock);
    pthread_cond_destroy(&vm->rq_cond);
    pthread_mutex_destroy(&vm->procs_lock);
    pthread_mutex_destroy(&vm->wait_lock);
    pthread_cond_destroy(&vm->defer_close_cv);
    pthread_mutex_destroy(&vm->sym_lock);
    pthread_mutex_destroy(&vm->retired_lock);
    pthread_mutex_destroy(&vm->oom_mutex);
    free(vm->oom_report);
    vm->oom_report = NULL;
    /* retired buffers displaced by append-time growth (see vm_retire_buf)
     * — freed only now that no thread can hold a pointer */
    for (int i = 0; i < vm->retired_count; i++)
        free(vm->retired_bufs[i]);
    free(vm->retired_bufs);
    /* .tabc 图像态（装载侧 build_consts 建；见 ta.h VM 结构体注释）。
     * 常量表里字符串是唯一 malloc 的 kind，按 tag 释放 payload 后还数组。 */
    free(vm->words);
    free(vm->fn_entry);
    free(vm->fn_args);
    free(vm->fn_maxd);
    if (vm->g_consts) {
        for (long k = 0; k < vm->nconsts; k++)
            if (val_tag(vm->g_consts[k]) == TAG_STRING)
                free((void *)(uintptr_t)lpayload(vm->g_consts[k]));
        free(vm->g_consts);
    }
    for (int i = 0; i < vm->fn_names_count; i++)
        free(vm->fn_names[i]);
    free(vm->fn_names);
    for (int i = 0; i < vm->sym_count; i++)
        free(vm->symbols[i]);
    free(vm->symbols);
    free(vm->sym_index.slots);
    free(vm->cfunc_index.slots);
    free(vm->runq);
    free(vm->defer_close_fds);
    if (vm->wake_pipe_r >= 0)
        close(vm->wake_pipe_r);
    if (vm->wake_pipe_w >= 0)
        close(vm->wake_pipe_w);
    for (int i = 0; i < vm->cfunc_count; i++)
        free(vm->cfuncs[i].name);
    for (int i = 0; i < vm->mod_count; i++)
        free(vm->mod_names[i]);
    free(vm->mod_names);
    free(vm->mod_funcs);
    free(vm->mod_nfuncs);
    free(vm);
}

/* ============================================================
 * 'oom 报告缓冲的薄入口（写点 = proc_oom_finish，读点 = 内省模块）
 * ============================================================ */

void vm_oom_report_reset(VM *vm) {
    OomReport *r = vm->oom_report;
    if (!r)
        return;
    /* 墙上钟（CLOCK_REALTIME）：事后 attach 的人要能把它对到自己日志上的
     * 时刻；单调钟做不到这件事。 */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    pthread_mutex_lock(&vm->oom_mutex);
    r->len = 0;
    r->truncated = 0;
    r->ts_ms = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    pthread_mutex_unlock(&vm->oom_mutex);
}

/* 追加一段文本。写满时按行截：只收下完整的行（文本里最后一个 '\n' 之前），
 * 绝不把半行留在报告里 —— 报告是给人读的多行文本，截在半行比没有更误导。
 * 截过之后余下的文本一律丢掉：中间缺一段的拼接比干脆截断更难解释。 */
void vm_oom_report_append(VM *vm, const char *text, int len) {
    OomReport *r = vm->oom_report;
    if (!r || !text || len <= 0)
        return;
    pthread_mutex_lock(&vm->oom_mutex);
    if (!r->truncated) {
        int room = TA_OOM_REPORT_MAX - r->len;
        if (len > room) {
            int cut = -1;
            for (int i = room - 1; i >= 0; i--)
                if (text[i] == '\n') {
                    cut = i + 1;
                    break;
                }
            r->truncated = 1;
            len = cut; /* -1 = 连一行都收不下：只标截断，不动已存的文本 */
        }
        if (len > 0) {
            memcpy(r->text + r->len, text, (size_t)len);
            r->len += len;
        }
    }
    pthread_mutex_unlock(&vm->oom_mutex);
}

int vm_oom_report_read(VM *vm, char *out, int cap, int64_t *ts_ms, int *truncated) {
    int64_t ts = 0;
    int tr = 0;
    int n = 0;
    OomReport *r = vm->oom_report;
    if (r) {
        pthread_mutex_lock(&vm->oom_mutex);
        n = r->len;
        if (n > cap)
            n = cap;
        if (n < 0)
            n = 0;
        if (n > 0)
            memcpy(out, r->text, (size_t)n);
        ts = r->ts_ms;
        tr = r->truncated;
        pthread_mutex_unlock(&vm->oom_mutex);
    }
    if (ts_ms)
        *ts_ms = ts;
    if (truncated)
        *truncated = tr;
    return n;
}

/* ============================================================
 * C function registration
 * ============================================================ */

/* print: same behavior as the deleted OP_PRINT opcode — print_val +
 * newline + flush, evaluates to nil. Typecheck pins arity to 1. */
static Val cfunc_print(VM *vm, Proc *p, Val *args, int nargs) {
    print_val(vm, args[0]);
    printf("\n");
    fflush(stdout);
    return val_nil();
}

/* not: boolean negation (issue #586). Typecheck pins the argument to Bool;
 * through dynamic boundaries any other value is negated by truthiness
 * (TAG_NIL / TAG_FALSE are false, everything else true — val_is_true),
 * so the cfunc is total like the lazy C modules' typed cfuncs. */
static Val cfunc_not(VM *vm, Proc *p, Val *args, int nargs) {
    return val_is_true(args[0]) ? val_false() : val_true();
}

void vm_register(VM *vm, const char *name, TaCFunc fn, int nargs) {
    /* 静默 return 会让「第 129 个 cfunc 没注册上」变成远处一句
     * "provides no ..."：ai6 deps 测试恰好在懒加载 timer 之前用满 128，
     * timer 的三原语只挤进两个。容量不足必须当场说清楚。 */
    if (vm->cfunc_count >= MAX_CFUNCS) {
        fprintf(stderr,
                "tavm: C function registry full (%d) while registering '%s' — "
                "raise MAX_CFUNCS in ta.h and rebuild all modules\n",
                MAX_CFUNCS, name);
        exit(1);
    }
    char *dup = strdup(name);
    if (!dup)
        return;
    vm->cfuncs[vm->cfunc_count].name = dup;
    vm->cfuncs[vm->cfunc_count].fn = fn;
    vm->cfuncs[vm->cfunc_count].nargs = nargs;
    /* 先进哈希，后发布 count（哈希条目先可见，读到的 cfuncs[idx] 已填好） */
    name_hash_insert(vm, &vm->cfunc_index, vm->cfunc_count, vm->cfunc_count + 1, cfunc_name_at);
    vm->cfunc_count++;
}

/* ============================================================
 * Module registration
 * ============================================================ */

void vm_register_module(VM *vm, const char *name, TaFunc *funcs, int nfuncs) {
    /* Track in module registry */
    if (vm->mod_count >= vm->mod_cap) {
        int new_cap = vm->mod_cap ? vm->mod_cap * 2 : 16;
        TaFunc **new_funcs = realloc(vm->mod_funcs, new_cap * sizeof(TaFunc *));
        int *new_nfuncs = realloc(vm->mod_nfuncs, new_cap * sizeof(int));
        char **new_names = realloc(vm->mod_names, new_cap * sizeof(char *));
        if (!new_funcs || !new_nfuncs || !new_names) {
            free(new_funcs);
            free(new_nfuncs);
            free(new_names);
            return;
        }
        vm->mod_funcs = new_funcs;
        vm->mod_nfuncs = new_nfuncs;
        vm->mod_names = new_names;
        vm->mod_cap = new_cap;
    }
    vm->mod_funcs[vm->mod_count] = funcs;
    vm->mod_nfuncs[vm->mod_count] = nfuncs;
    vm->mod_names[vm->mod_count] = strdup(name);
    vm->mod_count++;

    /* Register each function as "module.funcname" in cfunc table */
    for (int i = 0; i < nfuncs; i++) {
        int qlen = (int)(strlen(name) + 1 + strlen(funcs[i].name) + 1);
        char *qualified = malloc(qlen);
        snprintf(qualified, qlen, "%s.%s", name, funcs[i].name);
        vm_register(vm, qualified, funcs[i].fn, funcs[i].nargs);
        free(qualified);
    }
}

/* 冻结前缀（main.c host_vm_init 静态注册的纯 C 模块，即 vm）里有这个模块吗。
 * mod 是 "<mod>.<fn>" 里的模块部分，可能不带 NUL 结尾。
 *
 * 判据必须只看**冻结前缀**，不能看整个注册表：懒加载 dylib（str/file/os/
 * sexp/buffer/cov/…）也会 vm_register_module，于是「这是宿主内建的模块吗」
 * 退化成「本进程此前有人碰过它吗」——同一个 miss 的报错随装载顺序变。
 * --cov 插桩镜像自己先调 cov.hit，恰好会把 cov 注册掉，cov.nosuchop 就从
 * "provides no (lib/cov.dylib)"（#281 的三分法）降级成通用报错。 */
int vm_host_module_registered(VM *vm, const char *mod, int mod_len) {
    for (int i = 0; i < vm->host_mod_count; i++) {
        const char *n = vm->mod_names[i];
        if ((int)strlen(n) == mod_len && strncmp(n, mod, (size_t)mod_len) == 0)
            return 1;
    }
    return 0;
}

/* Find a C function by qualified name (e.g. "http.parse_request").
 * Returns cfunc index or -1 if not found. */
int vm_find_cfunc(VM *vm, const char *name) {
    if (vm->cfunc_index.cap > 0)
        return name_hash_lookup(&vm->cfunc_index, vm, name, ta_name_hash(name), cfunc_name_at);
    for (int i = 0; i < vm->cfunc_count; i++) {
        if (strcmp(vm->cfuncs[i].name, name) == 0)
            return i;
    }
    return -1;
}

/* ============================================================
 * Module / import resolution (.ta files)
 * ============================================================ */

/* parse_source stub — C reader removed, TA parser handles parsing. */
static Val parse_source(VM *vm, Proc *sp, const char *src) { return val_nil(); }

/* Freeze the host prefix of the module registry — see is_builtin_module. */
void vm_seal_host_modules(VM *vm) { vm->host_mod_count = vm->mod_count; }

/* Is `name` a host C module? Such imports are compile-time no-ops: their
 * dotted names resolve through typecheck's builtin promise chain (permissive
 * unknown-call) and — at link time — through find_cfunc_autoload.
 *
 * 两个答案来源：
 *   - 注册表冻结前缀（vm）：host_vm_init 静态注册的纯 C 模块，
 *     无 lib/<name>.ta 可装载。
 *   - "net"/"timer" 硬编码：已下沉为 lazy dylib（lib/net.dylib /
 *     lib/timer.dylib），原语保留原全名（tcp.ta 的 external_fn 签名与
 *     typecheck promises 长在这些词表上），且没有 TA lift 层——import
 *     必须保持 no-op，否则解析器会找一个不存在的 lib/<name>.ta。注册表
 *     前缀不能承载：注册表里出现该名会让 find_cfunc_autoload 的冻结前缀
 *     门把懒加载短路成 "unknown function"。
 *
 * Only the frozen host prefix counts. A lazy dylib (str/file/os/sexp/buffer)
 * also calls vm_register_module, from vm_load_self, the moment anything
 * calls into it — so consulting the whole registry made this answer depend
 * on load order: a driver whose own bytecode already used buffer had the
 * name registered before it compiled anything, `import buffer` turned into
 * a no-op, and lib/buffer.ta — the Buffer ADT + Result lift, which has no C
 * counterpart at all — never loaded ("C module 'buffer' provides no
 * 'buffer.new'"). The dylibs' own headers state the invariant this keeps:
 * they load lazily *after* compile-time import resolution, so
 * is_builtin_module stays false while the import is being resolved. */
static int is_builtin_module(VM *vm, const char *name) {
    /* net/timer/cov：dylib-backed 词汇（lib/{net,timer,cov}.dylib）。
     * 无 TA lift 层，import 恒 no-op；注册表不能承载（同 net 的两条理由）。 */
    if (strcmp(name, "net") == 0 || strcmp(name, "timer") == 0 || strcmp(name, "cov") == 0)
        return 1;
    return vm_host_module_registered(vm, name, (int)strlen(name));
}

/* ============================================================
 * vm C module — spawn, get_arg, tokvec, time
 * ============================================================ */

/* Global argv for bootstrap mode */
static int g_argc = 0;
static char **g_argv = NULL;

void vm_set_argv(int argc, char **argv) {
    g_argc = argc;
    g_argv = argv;
}

/* Read back the argv that vm_set_argv stored (used by the os module). */
void vm_get_argv(int *argc, char ***argv) {
    *argc = g_argc;
    *argv = g_argv;
}

/* (vm.get_arg [idx]) -> String
 * Returns target arg by index (0-based, after flags).
 * With no arg, returns index 0 (backward compatible). */
static Val vm_get_arg_fn(VM *vm, Proc *p, Val *args, int nargs) {
    int start = 1;
    if (g_argc >= 2 &&
        (strcmp(g_argv[1], "--bootstrap") == 0 || strcmp(g_argv[1], "--bootstrap-emit") == 0))
        start = 2;
    int idx = 0;
    if (nargs >= 1 && val_is_int(args[0]))
        idx = (int)val_get_int(args[0]);
    int arg_idx = start + idx;
    if (arg_idx >= g_argc || !g_argv[arg_idx])
        return val_string(p, "", 0);
    return val_string(p, g_argv[arg_idx], (int)strlen(g_argv[arg_idx]));
}

/* (vm.cfunc_index sym_or_name) -> Int
 * Returns the C function registry index for the given name, or -1.
 * No compiler callers any more: the compiler emits C-module calls by
 * name, and link_unit resolves the cfunc index at load time
 * (find_cfunc_autoload in src/main.c). Kept as a query primitive (the
 * typechecker still pins its type). */
static Val vm_cfunc_index_fn(VM *vm, Proc *p, Val *args, int nargs) {
    const char *name = NULL;
    if (val_is_symbol(args[0])) {
        name = vm_symbol_name(vm, val_get_symbol(args[0]));
    } else if (val_is_string(args[0])) {
        name = val_get_string(args[0])->data;
    }
    if (!name)
        return val_int(-1);
    for (int i = 0; i < vm->cfunc_count; i++) {
        if (strcmp(vm->cfuncs[i].name, name) == 0)
            return val_int(i);
    }
    return val_int(-1);
}

/* (vm.is_builtin_module name) -> Bool
 * Returns true if the given module name is a C-registered builtin. */
static Val vm_is_builtin_module_fn(VM *vm, Proc *p, Val *args, int nargs) {
    const char *name = NULL;
    if (val_is_string(args[0]))
        name = val_get_string(args[0])->data;
    if (!name)
        return val_false();
    return is_builtin_module(vm, name) ? val_true() : val_false();
}

/* (vm.parse_source src) -> List
 * Parses source text into a list of top-level forms using the C reader.
 * Returns nil on empty/invalid input.
 *
 * NOTE: Must strdup the source — parse_source allocates many heap
 * objects which can trigger GC. The moving GC invalidates the raw
 * pointer into the original HeapString. */
static Val vm_parse_source_fn(VM *vm, Proc *p, Val *args, int nargs) {
    if (!val_is_string(args[0]))
        return val_nil();
    const char *src = val_get_string(args[0])->data;
    char *copy = strdup(src);
    if (!copy)
        return val_nil();
    Val result = parse_source(vm, p, copy);
    free(copy);
    return result;
}

/* ============================================================
 * Token vector — O(1) random access for TA parser
 * ============================================================ */
/* A token is one of lib/bootstrap/tokenizer.ta's `Token` variants, i.e. a
 * tagged tuple (tuple 'Kind payload? at): slot 0 is the kind symbol, the LAST
 * slot is the 0-based source offset, and a variant with a payload keeps it in
 * slot 1 (int for TNum/TLparen, string for the rest). Flattening the three
 * fields into ints/bytes here — instead of holding Vals — keeps the vector
 * invisible to the GC: the parser asks for one kind / payload / offset per
 * call, in any order, and never sees the tuple again. */
typedef struct {
    int type_idx; /* interned symbol index for the token kind */
    int val_type; /* 0=none, 1=int, 2=string */
    int64_t num;
    int64_t at; /* 0-based source offset of the token's first char */
    char *str;
    int str_len; /* byte length of str — payloads may contain NUL (#566) */
} TokEntry;

typedef struct {
    int len;
    TokEntry *entries;
} TokVec;

/* 句柄是 Resource（src/resource.c，issue #401）：payload 在堆外，GC 只看
 * 得到一个固定大小的 header；归属校验、随 send 移交、close 确定性释放、
 * GC / proc_die / teardown 三重兜底全是资源机制自带的。这里因此不再有
 * per-proc registry、id 与释放钩子 —— 原先那套（Proc.tok_vecs 链表 +
 * 线性查找 + proc_die/vm_free 两处清理）就是资源机制的又一份实现。 */
static void tokvec_dtor(void *ptr) {
    TokVec *v = ptr;
    for (int i = 0; i < v->len; i++)
        free(v->entries[i].str);
    free(v->entries);
    free(v);
}

/* tok_kind_of_ctor — Token 变体的构造器符号 → 解析器用的裸标签下标。
 *
 * token 是 tokenizer.ta 的 `Token` 变体，slot 0 存的是构造器符号：它跨模块
 * 被 mangle 成 "<模块前缀>.T<标签>"（driver.ta 的 qualify_unit_forms），而解析
 * 器比的是裸标签（'ident / 'int / …）。压扁 token vec 正是这两套名字唯一的
 * 交接点，所以在这里折回：取最后一段、去掉开头的 'T'、首字母小写。变体名的
 * 约定在 tokenizer.ta 的 `type Token` 上面写着，test/basic/tokvec-api.ta 钉住
 * 它；不成约定（没有 'T' 前缀）就原样返回，让解析器那头响亮地失败。 */
static int tok_kind_of_ctor(VM *vm, int ctor_idx) {
    const char *name = vm_symbol_name(vm, (uint32_t)ctor_idx);
    if (!name)
        return ctor_idx;
    const char *tag = strrchr(name, '.');
    tag = tag ? tag + 1 : name;
    if (tag[0] != 'T' || tag[1] == '\0')
        return ctor_idx;
    size_t n = strlen(tag + 1);
    char buf[32];
    if (n >= sizeof buf)
        return ctor_idx;
    memcpy(buf, tag + 1, n + 1);
    if (buf[0] >= 'A' && buf[0] <= 'Z')
        buf[0] = (char)(buf[0] - 'A' + 'a');
    return vm_intern_symbol(vm, buf);
}

static Val vm_make_tok_vec_fn(VM *vm, Proc *p, Val *args, int nargs) {
    if (!val_is_pair(args[0]))
        return val_nil();

    Val cur = args[0];
    int len = 0;
    while (val_is_pair(cur)) {
        len++;
        cur = val_get_cdr(cur);
    }

    TokVec *vec = malloc(sizeof(TokVec));
    if (!vec)
        abort(); /* 与其它堆构造子同款：OOM 直接 abort */
    vec->len = len;
    vec->entries = calloc((size_t)len, sizeof(TokEntry));
    if (!vec->entries)
        abort();

    cur = args[0];
    for (int i = 0; i < len; i++) {
        Val tok = val_get_car(cur);
        TokEntry *e = &vec->entries[i];
        if (val_is_tuple(tok)) {
            int tlen = val_tuple_len(tok);
            Val kind = val_tuple_get(tok, 0);
            if (val_is_symbol(kind))
                e->type_idx = tok_kind_of_ctor(vm, (int)val_get_symbol(kind));
            if (val_is_int(val_tuple_get(tok, tlen - 1)))
                e->at = val_get_int(val_tuple_get(tok, tlen - 1));
            if (tlen > 2) { /* (tuple 'Kind payload at): 3 slots */
                Val payload = val_tuple_get(tok, 1);
                if (val_is_int(payload)) {
                    e->val_type = 1;
                    e->num = val_get_int(payload);
                } else if (val_is_string(payload)) {
                    HeapString *hs = val_get_string(payload);
                    e->val_type = 2;
                    e->str_len = (int)hs->len;
                    e->str = malloc((size_t)hs->len + 1);
                    memcpy(e->str, hs->data, (size_t)hs->len);
                    e->str[hs->len] = '\0';
                }
            }
        }
        cur = val_get_cdr(cur);
    }
    return ta_resource_new(p, vec, tokvec_dtor);
}

/* tok_type / tok_val / tok_at 共同的前奏：开句柄、取 TokVec、取下标。
 * 「打不开」（错型 / 已随投递移交 / 已释放）与「越界」都返回 NULL —— 两者对
 * 调用方是同一件事（这个下标上没有 token），兜底值各自给（'eof / nil / 0）。
 * 越界检查必须在这一份里：三个调用方都直接 vec->entries[pos] 取值。 */
static TokVec *tok_lookup(Proc *p, Val *args, int *pos) {
    HeapResource *r;
    if (ta_resource_open(args[0], p, &r, -1) != 0)
        return NULL;
    TokVec *vec = r->res->ptr;
    *pos = (int)val_get_int(args[1]);
    if (*pos < 0 || *pos >= vec->len)
        return NULL;
    return vec;
}

static Val vm_tok_type_fn(VM *vm, Proc *p, Val *args, int nargs) {
    int pos;
    TokVec *vec = tok_lookup(p, args, &pos);
    if (!vec)
        return val_symbol((uint32_t)vm_intern_symbol(vm, "eof"));
    return val_symbol((uint32_t)vec->entries[pos].type_idx);
}

static Val vm_tok_val_fn(VM *vm, Proc *p, Val *args, int nargs) {
    int pos;
    TokVec *vec = tok_lookup(p, args, &pos);
    if (!vec)
        return val_nil();
    TokEntry *e = &vec->entries[pos];
    switch (e->val_type) {
    case 1:
        return val_int(e->num);
    case 2:
        return val_string(p, e->str, e->str_len);
    default:
        return val_nil();
    }
}

static Val vm_tok_at_fn(VM *vm, Proc *p, Val *args, int nargs) {
    int pos;
    TokVec *vec = tok_lookup(p, args, &pos);
    if (!vec)
        return val_int(0); /* 打不开 / 越界：0 == "start of file" */
    return val_int(vec->entries[pos].at);
}

static Val vm_free_tok_vec_fn(VM *vm, Proc *p, Val *args, int nargs) {
    HeapResource *r;
    if (ta_resource_open(args[0], p, &r, 1) != 0)
        return val_nil();   /* 错型 / 已移交：没有可释放的 */
    ta_resource_release(r); /* 已释放时是 no-op：重复 close 幂等 */
    return val_nil();
}

/* vm.time_ms() -> int — monotonic clock in milliseconds (rate limiting etc). */
static Val vm_time_ms_fn(VM *vm, Proc *p, Val *args, int nargs) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return val_int((int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

/* vm.time_us() -> int — monotonic clock in microseconds. TA ints are
 * int48 (±~1.4e14): µs since boot stays in range for ~4.5 years, while
 * raw ns would overflow after ~1.6 days of machine uptime. */
static Val vm_time_us_fn(VM *vm, Proc *p, Val *args, int nargs) {
    return val_int((int64_t)(prof_now_ns() / 1000));
}

/* (prof.dump path) -> Int */
int prof_dump_snapshot(VM *vm, const char *path);

static Val vm_prof_dump_fn(VM *vm, Proc *p, Val *args, int nargs) {
    (void)p;
    (void)nargs;
    if (!atomic_load_explicit(&vm->prof_live_armed, memory_order_relaxed))
        return val_int(-1); /* 未武装（--profile / TA_PROF 都没设）：拒绝 */
    if (!val_is_string(args[0]))
        return val_int(-1);
    return val_int(prof_dump_snapshot(vm, val_get_string(args[0])->data) ? 0 : -1);
}

/* vm.backtrace() -> String — the calling process's TA call stack, leaf..root,
 * one "at <fn>\n" line per frame, capped at VM_BACKTRACE_MAX frames / 4 KiB.
 * Empty string when the image never installed a walker (v1) or the process
 * has no frames. Same frame graph the CRASH report and sampler use
 * (vm_walk_stack + vm_fn_name); unlike those it is a *value* the caller can
 * attach to an error instead of dying. */
#define VM_BACKTRACE_MAX 64
static Val vm_backtrace_fn(VM *vm, Proc *p, Val *args, int nargs) {
    (void)args;
    (void)nargs;
    int frames[VM_BACKTRACE_MAX];
    int depth = vm_walk_stack(vm, p, frames, VM_BACKTRACE_MAX);
    char buf[4096];
    int n = 0;
    for (int i = 0; i < depth; i++) {
        const char *name = vm_fn_name(vm, frames[i]);
        if (!name || !*name)
            continue; /* 匿名帧（entry 跳板）：对 error 栈是噪声，跳过 */
        int k = snprintf(buf + n, sizeof buf - (size_t)n, "at %s\n", name);
        if (k < 0 || (size_t)n + (size_t)k >= sizeof buf)
            break; /* 超长：整帧丢弃，避免截断半行 */
        n += k;
    }
    return val_string(p, buf, n);
}

static TaFunc vm_module_funcs[] = {{"time_ms", vm_time_ms_fn, 0},
                                   {"time_us", vm_time_us_fn, 0},
                                   {"backtrace", vm_backtrace_fn, 0},
                                   {"get_arg", vm_get_arg_fn, 1},
                                   {"prof_dump", vm_prof_dump_fn, 1},
                                   {"cfunc_index", vm_cfunc_index_fn, 1},
                                   {"is_builtin_module", vm_is_builtin_module_fn, 1},
                                   {"parse_source", vm_parse_source_fn, 1},
                                   {"make_tok_vec", vm_make_tok_vec_fn, 1},
                                   {"tok_type", vm_tok_type_fn, 2},
                                   {"tok_val", vm_tok_val_fn, 2},
                                   {"tok_at", vm_tok_at_fn, 2},
                                   {"free_tok_vec", vm_free_tok_vec_fn, 1},
                                   {NULL, NULL, 0}};

void vm_register_vm_module(VM *vm) { vm_register_module(vm, "vm", vm_module_funcs, 13); }