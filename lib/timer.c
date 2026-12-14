/*
 * timer.c — Erlang-style timers, driven by the scheduler's poll loop
 *
 * Lazy C dylib（lib/timer.dylib）：不经 main.c 静态注册，首个 timer.*
 * 引用触发 find_cfunc_autoload → dlopen → vm_load_self。`import timer`
 * 保持 no-op（api.c is_builtin_module 硬编码，同 net——本模块无 TA lift
 * 层，lib/timer.ta 仅是文档）。
 *
 * The timer table hangs off the SAME poll mechanism as net I/O: the
 * scheduler (io_poller_thread in multi-thread mode, the worker loop in
 * single-thread mode) clamps its poll() timeout to
 * timer_next_deadline_ms() and calls timer_fire_expired() on every tick.
 * There is no separate timer thread and no second event loop — see the
 * poll-unification requirement in docs/stdlib-port-plan.md (batch 3).
 *
 *   timer.send_after(pid, ms, msg)    one-shot: deliver msg to pid after
 *                                     ms; returns a timer id (> 0)
 *   timer.send_interval(pid, ms, msg) periodic: deliver every ms until
 *                                     cancelled; returns a timer id
 *   timer.cancel(id)                  1 if a pending timer was cancelled,
 *                                     0 if the id already fired / is
 *                                     unknown (same convention as Erlang:
 *                                     cancelling is always safe)
 *
 * Data structure: a singly-linked list kept sorted by deadline. Timers
 * registered by an actor run are few, and the two hot operations the
 * scheduler performs per tick — earliest-deadline peek and due-fire
 * pop — are O(1) on a sorted list. Cancel / insert are O(n) with tiny
 * constants; a heap would buy nothing at this scale but cost the
 * sift-up/down code.
 *
 * Message capture: at registration the message tree is snapshotted into
 * a malloc'd MsgFragment (val_tree_size/frag_copy — plain malloc, GC
 * invisible), so the timer outlives the caller's heap collections and
 * even the caller itself. On fire the snapshot is delivered through
 * mbox_deliver, the same path as a regular send (a dead target simply
 * drops the message).
 *
 * TimerState is process-lifetime, per-VM, lazily registered — same
 * convention as net.c's NetState registry (tavm runs one VM per process).
 */

#include "ta.h"
#include <pthread.h>
#include <stdlib.h>

typedef struct Timer {
    int64_t id;
    int target_pid;
    int64_t interval_ms;  /* 0 = one-shot (send_after), > 0 = interval */
    int64_t deadline_ms;  /* next fire time, monotonic ms */
    MsgFragment *frag;    /* malloc'd message snapshot (GC-invisible) */
    struct Timer *next;   /* sorted by deadline_ms ascending */
    int cancel_requested; /* set by cancel while the timer was mid-fire
                             (off-list in the pop→deliver→re-arm window);
                             the re-arm path checks it and frees instead */
} Timer;

typedef struct TimerState {
    VM *vm;
    pthread_mutex_t lock;
    Timer *head;     /* sorted by deadline_ms ascending, NULL = none */
    int64_t next_id; /* ids count from 1; 0 is the "invalid" id */
    Timer *firing;   /* the one timer currently mid-fire (popped, not yet
                        re-armed/freed), or NULL. timer_fire_expired runs
                        from a single thread per VM (the poller thread in
                        multi-thread mode, the worker loop otherwise), so
                        one slot suffices; cancel consults it to catch a
                        cancel racing an in-flight periodic fire. */
    struct TimerState *next_state;
} TimerState;

static TimerState *g_timer_states = NULL;
static pthread_mutex_t g_timer_lock = PTHREAD_MUTEX_INITIALIZER;

/* Look up the per-VM TimerState, or NULL when none was ever created
 * (the scheduler's per-tick driver calls must not allocate for VMs
 * that never use timers). Creating callers pass create=1. */
static TimerState *find_timer_state(VM *vm) {
    pthread_mutex_lock(&g_timer_lock);
    for (TimerState *ts = g_timer_states; ts; ts = ts->next_state) {
        if (ts->vm == vm) {
            pthread_mutex_unlock(&g_timer_lock);
            return ts;
        }
    }
    pthread_mutex_unlock(&g_timer_lock);
    return NULL;
}

static TimerState *get_timer_state(VM *vm) {
    TimerState *ts = find_timer_state(vm);
    if (ts)
        return ts;
    ts = calloc(1, sizeof(TimerState));
    if (!ts)
        return NULL;
    ts->vm = vm;
    pthread_mutex_init(&ts->lock, NULL);
    pthread_mutex_lock(&g_timer_lock);
    /* Re-check: a concurrent registrant may have created it first. The
     * duplicate (if any) is never used again and, like every TimerState,
     * reclaimed at process exit. */
    for (TimerState *e = g_timer_states; e; e = e->next_state) {
        if (e->vm == vm) {
            pthread_mutex_unlock(&g_timer_lock);
            free(ts);
            return e;
        }
    }
    ts->next_state = g_timer_states;
    g_timer_states = ts;
    pthread_mutex_unlock(&g_timer_lock);
    return ts;
}

/* Sorted insert; caller holds ts->lock. */
static void timer_insert(TimerState *ts, Timer *t) {
    Timer **pp = &ts->head;
    while (*pp && (*pp)->deadline_ms <= t->deadline_ms)
        pp = &(*pp)->next;
    t->next = *pp;
    *pp = t;
}

static int64_t timer_register(VM *vm, Proc *caller, int target_pid, int64_t ms, int64_t interval_ms,
                              Val msg) {
    TimerState *ts = get_timer_state(vm);
    if (!ts)
        return 0;
    /* 资源禁令（docs/c-resource-design.md §4）：快照注册 + 延迟投递 + 间隔
     * 重复投递（同一份快照每周期投给不同 actor → 必然 double-free），且
     * fire 在 poller 线程上无属主可改写 —— timer 消息不支持资源。需要
     * 「定时后给别人用」，发 pid/符号让接收方自己创建资源。cfunc 上下文
     * 不能自己 die：置 cfunc_die 由 vm.c 统一收口，这里返回 0（结果丢弃）。*/
    if (val_has_resource(msg)) {
        caller->cfunc_die = "resource";
        return 0;
    }
    /* Snapshot the message before it can be collected with the caller's
     * heap: this is plain malloc outside any fromspace (see the fragment
     * comment in scheduler.c). */
    MsgFragment *frag = malloc(sizeof(MsgFragment) + val_tree_size(msg, 0, NULL));
    if (!frag)
        return 0;
    frag->next = NULL;
    frag->size = 0;
    frag->root = frag_copy(frag, msg);
    Timer *t = calloc(1, sizeof(Timer));
    if (!t) {
        free(frag);
        return 0;
    }
    pthread_mutex_lock(&ts->lock);
    /* Ownership transfers at timer_insert: once published, `t` belongs to
     * the poller thread — with ms clamped to 0 it can pop, fire and free
     * this timer before this worker resumes. Reading t->id after the
     * unlock was a real use-after-free (the returned id could be garbage),
     * so no field of `t` may be touched past timer_insert; capture the
     * return value beforehand. */
    int64_t id = ++ts->next_id;
    t->id = id;
    t->target_pid = target_pid;
    t->interval_ms = interval_ms;
    t->deadline_ms = mono_now_ms() + ms;
    t->frag = frag;
    timer_insert(ts, t);
    pthread_mutex_unlock(&ts->lock);
    /* A poll() already blocked on the lazy 100ms cap must re-scan and
     * adopt the new (earlier) deadline. */
    vm_wake_poller(vm);
    return id;
}

int64_t timer_next_deadline_ms(VM *vm) {
    TimerState *ts = find_timer_state(vm);
    if (!ts)
        return -1;
    pthread_mutex_lock(&ts->lock);
    int64_t d = ts->head ? ts->head->deadline_ms : -1;
    pthread_mutex_unlock(&ts->lock);
    return d;
}

void timer_fire_expired(VM *vm, int64_t now_ms) {
    TimerState *ts = find_timer_state(vm);
    if (!ts)
        return;
    for (;;) {
        pthread_mutex_lock(&ts->lock);
        Timer *t = ts->head;
        if (!t || t->deadline_ms > now_ms) {
            pthread_mutex_unlock(&ts->lock);
            return;
        }
        ts->head = t->next;
        ts->firing = t; /* cancel can now see (and flag) the in-flight timer */
        pthread_mutex_unlock(&ts->lock);

        /* Deliver outside the timer lock: mbox_deliver takes the target's
         * mbox_lock, and holding ts->lock across it would create a
         * second lock order (timer -> mbox) next to none elsewhere.
         * Same bounding as LB_SEND (src/vm.c); the lookup itself must go
         * through vm_proc_lookup — this runs on the poller thread, and
         * proc_die clears procs[] slots under procs_lock. */
        Proc *target = vm_proc_lookup(vm, t->target_pid);
        /* PROC_DEAD is final (pids are never reused), so once the target is
         * observed dead this timer can never deliver again. */
        int target_dead = (target == NULL) || atomic_load(&target->state) == PROC_DEAD;
        if (!target_dead)
            mbox_deliver(vm, NULL, target, t->frag->root); /* fire 在 poller 线程：无 sender */

        pthread_mutex_lock(&ts->lock);
        ts->firing = NULL;
        int rearm = t->interval_ms > 0 && !target_dead && !t->cancel_requested;
        if (rearm) {
            /* Periodic: re-arm from `now` (not from the old deadline) so
             * a slow tick does not fire a burst of catch-up deliveries. */
            t->deadline_ms = now_ms + t->interval_ms;
            timer_insert(ts, t);
            pthread_mutex_unlock(&ts->lock);
        } else {
            pthread_mutex_unlock(&ts->lock);
            free(t->frag);
            free(t);
        }
    }
}

/* ============================================================
 * C functions — statically registered ("timer" module, like net)
 * ============================================================ */

static Val timer_c_send_after(VM *vm, Proc *p, Val *args, int nargs) {
    if (!val_is_int(args[1]))
        return val_int(0);
    int64_t ms = val_get_int(args[1]);
    if (ms < 0)
        ms = 0;
    return val_int(timer_register(vm, p, (int)val_get_pid(args[0]), ms, 0, args[2]));
}

static Val timer_c_send_interval(VM *vm, Proc *p, Val *args, int nargs) {
    if (!val_is_int(args[1]))
        return val_int(0);
    int64_t ms = val_get_int(args[1]);
    /* 0/negative is clamped to 1ms: interval_ms == 0 is the one-shot
     * sentinel at fire time, so an unclamped 0 would make send_interval
     * deliver exactly once instead of repeating. */
    if (ms < 1)
        ms = 1;
    return val_int(timer_register(vm, p, (int)val_get_pid(args[0]), ms, ms, args[2]));
}

static Val timer_c_cancel(VM *vm, Proc *p, Val *args, int nargs) {
    if (!val_is_int(args[0]))
        return val_int(0);
    int64_t id = val_get_int(args[0]);
    if (id <= 0)
        return val_int(0);
    TimerState *ts = find_timer_state(vm);
    if (!ts)
        return val_int(0);
    pthread_mutex_lock(&ts->lock);
    for (Timer **pp = &ts->head; *pp; pp = &(*pp)->next) {
        if ((*pp)->id == id) {
            Timer *t = *pp;
            *pp = t->next;
            pthread_mutex_unlock(&ts->lock);
            free(t->frag);
            free(t);
            return val_int(1);
        }
    }
    /* Not on the list: it may be mid-fire — popped, in the deliver window,
     * not yet re-armed. A cancel here used to be silently lost (return 0,
     * then the timer was re-inserted and kept firing forever). Flag the
     * in-flight timer so the re-arm path frees it instead. Only periodic
     * timers are cancellable in this window: a one-shot's delivery is not
     * recallable (documented: cancel after fire reports 0). */
    if (ts->firing && ts->firing->id == id && ts->firing->interval_ms > 0) {
        ts->firing->cancel_requested = 1;
        pthread_mutex_unlock(&ts->lock);
        return val_int(1);
    }
    pthread_mutex_unlock(&ts->lock);
    return val_int(0);
}

static TaFunc timer_funcs[] = {{"send_after", timer_c_send_after, 3},
                               {"send_interval", timer_c_send_interval, 3},
                               {"cancel", timer_c_cancel, 1},
                               {NULL, NULL, 0}};

/* Dynamic module entry: dlsym("vm_load_self") after dlopen (main.c
 * find_cfunc_autoload)。除注册 timer.* 三原语外，还向 VM 反向登记 poller
 * 钩子（ta.h VM.timer_deadline_hook/timer_fire_hook）——懒 dylib 无法被
 * core 静态调用，死线扫描由此转交本模块。 */
void vm_load_self(VM *vm) {
    vm_register_module(vm, "timer", timer_funcs, 3);
    vm->timer_deadline_hook = timer_next_deadline_ms;
    vm->timer_fire_hook = timer_fire_expired;
}