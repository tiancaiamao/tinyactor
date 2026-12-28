/*
 * lib/process.c — process module for TinyActor (built as lib/process.dylib / .so)
 *
 * Go os/exec-style child processes: spawn with stdin/stdout pipes, hand
 * the pipe fds to the caller (they go through the same net.read/net.write
 * + poller path as sockets), and reap on wait/close.
 *
 * The module is on the opaque Resource value (docs/c-resource-design.md):
 * no slot table, no generation handles, no lock. The child's bookkeeping
 * (pid + the two parent-side pipe fds) lives in a malloc'd ChildState
 * owned by the shared ResourcePayload; the actor-heap header (one per
 * holder, GC-moved) carries the ownership metadata. The TA side wraps
 * the payload value in the single-constructor ADT `type Proc { P(Resource) }`.
 *
 * Every operation runs the ta_resource_open preamble (src/resource.c, the
 * single definition of resolve + owner + released check): not owner → -2
 * (the Proc was sent away — the pipes and the child belong to the receiver
 * now, and this stale copy must not look inside a payload the receiver may
 * have freed), then released → -1. The TA layer keeps
 *   the raw ints for the fd accessors and wait/close (callers test < 0,
 *   signatures unchanged); lib/process.ta lifts raw_run's -1 to
 *   Err("spawn failed").
 *
 * dtor = proc_dtor, in the four release contexts
 * (docs/c-resource-design.md §6.1 — a process dtor may block in
 * waitpid/kill, by design):
 *   - GC / proc_die / vm_free run it directly: the holder is dead or
 *     dropped its last reference, so nobody can ever read the pipes
 *     again — close them (child sees eof/SIGPIPE), SIGKILL the child
 *     and reap it. Prompt (bounded by the kill), zombie-free, and no
 *     TA allocation / VM entry.
 *   - explicit wait()/close() reap FIRST (graceful, no signal — the v1
 *     contract: close() waits for the child to exit on its own) and
 *     clear pid/fds before releasing, so the dtor then only frees the
 *     state.
 *
 * Pipes and non-blocking (stdlib-port-plan Workstream C, v9): only the
 * TWO parent-held ends (write end of stdin, read end of stdout) get
 * O_NONBLOCK — a blocking read/write there would hang the worker and
 * break the net.c signal protocol (nil = suspended). The child's ends
 * must stay BLOCKING (an ordinary child would misread EAGAIN as an
 * error), but O_NONBLOCK is a file-status flag shared through dup2 via
 * the same open-file description. The ordering makes the window tiny:
 * the child dup2s and re-clears O_NONBLOCK on fd 0/1 immediately after
 * fork, while the parent sets O_NONBLOCK only on its own ends — which
 * are DIFFERENT open-file descriptions from the child's dup'd stdio, so
 * the parent's flip cannot reach the child. The child-side fcntl reset
 * is defense in depth for the fork race.
 *
 * The child's stderr is inherited, not piped (state is
 * {pid, stdin_fd, stdout_fd} per the plan) — a piped stderr nobody
 * reads would just fill up and block the child.
 *
 * argv: raw_run(cmd, argv) execs `cmd` with argv[0] = cmd, followed by
 * the elements of the TA cons list `argv` (Go os/exec.Command shape:
 * the list does NOT repeat the program). `cmd` is a full path — there
 * is no PATH search (access(cmd, X_OK) is checked before fork so a
 * nonexistent command fails the spawn with Err instead of surfacing
 * later as a child exit 127; the check is TOCTOU-racy by nature, exec
 * still remains the authority). Every element must be a string;
 * anything else is the -1 hard error.
 *
 * Lifetime: wait() reaps the child, closes the remaining pipe fds and
 * releases the resource (later operations see Err "closed"). close() is
 * the not-yet-waited cleanup path: close both pipes + graceful reap,
 * idempotent for every alias of the header (release clears its payload
 * pointer). A stale copy — sent away to another actor — can do neither
 * (-2): it could otherwise close the receiver's pipes or reap the
 * receiver's child.
 *
 * Pipe fd ownership: the two parent-side fds belong to the MODULE. The
 * caller borrows them for net.read / net.write and must NOT
 * net.close() them — the module closes them at wait/close/dtor, and a
 * second close of an already-closed number can hit an unrelated fd
 * that reused it (another actor's pipe, say) and kill it. Signal eof
 * to the child's stdin with process.close_stdin(p) instead.
 */

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#elif defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "io_fd.h"
#include "ta.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
/* Darwin has no pipe2. Serialize pipe + FD_CLOEXEC against our plain fork. */
static pthread_mutex_t inherit_lock = PTHREAD_MUTEX_INITIALIZER;
#endif

typedef struct {
    VM *vm;     /* 所属 VM：dtor 经 vm_close_fd 关闭（close-vs-poll 死锁防御，
                 * 见 src/scheduler.c 延迟关闭队列）；vm_free 时 poller 已停，
                 * vm_close_fd 退化为直接 close */
    pid_t pid;  /* child pid; -1 = reaped (wait/close already ran) */
    int in_fd;  /* parent's write end of the child's stdin pipe (-1 = closed) */
    int out_fd; /* parent's read end of the child's stdout pipe (-1 = closed) */
} ChildState;

static void proc_dtor(void *p) {
    ChildState *ps = (ChildState *)p;
    if (ps->in_fd >= 0)
        vm_close_fd(ps->vm, ps->in_fd);
    if (ps->out_fd >= 0)
        vm_close_fd(ps->vm, ps->out_fd);
    ps->in_fd = -1;
    ps->out_fd = -1;
    if (ps->pid != -1) {
        /* Nobody left to wait for this child (GC / proc_die / vm_free):
         * kill then reap — no signal semantics to preserve, and the kill
         * bounds the blocking waitpid. wait()/close() cleared pid first,
         * so their dtor pass lands here only on the free(). */
        kill(ps->pid, SIGKILL);
        waitpid(ps->pid, NULL, 0);
    }
    free(ps);
}

/* Build a NUL-terminated exec argv from cmd + a TA cons list of
 * strings: {cmd, elem..., NULL}. Returns NULL on bad types / OOM (the
 * caller has nothing to free on NULL). The copy is GC-invisible and
 * freed by the caller after fork. */
static char **proc_build_argv(VM *vm, Val cmd, Val argv) {
    if (!val_is_string(cmd))
        return NULL;
    HeapString *hs = val_get_string(cmd);

    int count = 0;
    Val node = argv;
    while (val_is_pair(node)) {
        if (!val_is_string(val_get_car(node)))
            return NULL;
        count++;
        node = val_get_cdr(node);
    }
    if (!val_is_nil(node))
        return NULL;

    char **av = malloc((size_t)(count + 2) * sizeof(char *));
    if (!av)
        return NULL;
    av[0] = malloc((size_t)hs->len + 1);
    if (!av[0]) {
        free(av);
        return NULL;
    }
    memcpy(av[0], hs->data, (size_t)hs->len);
    av[0][hs->len] = '\0';
    int i = 1;
    node = argv;
    while (val_is_pair(node)) {
        HeapString *e = val_get_string(val_get_car(node));
        av[i] = malloc((size_t)e->len + 1);
        if (!av[i]) { /* nothing smarter to do on OOM here */
            while (i > 0)
                free(av[--i]);
            free(av);
            return NULL;
        }
        memcpy(av[i], e->data, (size_t)e->len);
        av[i][e->len] = '\0';
        i++;
        node = val_get_cdr(node);
    }
    av[count + 1] = NULL;
    return av;
}

static void proc_free_argv(char **av) {
    for (int i = 0; av[i]; i++)
        free(av[i]);
    free(av);
}

/* Spawn cmd with argv (TA cons list of strings). stdin/stdout are
 * pipes (child ends blocking, parent ends O_NONBLOCK); stderr is
 * inherited. Returns the new resource value, or Int -errno on failure
 * (usage errors report -EINVAL; the TA layer lifts by tag and formats
 * the errno text). The state
 * and its resource are created BEFORE the fork, so every failure path
 * just releases — the dtor sees sentinel-cleared fields and only frees
 * the state. */
static Val process_raw_run(VM *vm, Proc *p, Val *args, int nargs) {
    char **av = proc_build_argv(vm, args[0], args[1]);
    if (!av)
        return val_int(-ENOMEM); /* types pre-checked above, so NULL is OOM */
    const char *cmd = av[0];
    /* Fail fast on a missing / non-executable cmd — see the argv note
     * in the header comment (exec remains the authority; a cmd that
     * slips through still surfaces as a child exit 127 at wait). */
    if (access(cmd, X_OK) != 0) {
        int err = errno;
        proc_free_argv(av);
        return val_int(-err);
    }

    ChildState *ps = (ChildState *)malloc(sizeof(ChildState));
    if (!ps) {
        proc_free_argv(av);
        abort(); /* OOM: same treatment as every constructor */
    }
    ps->vm = vm;
    ps->pid = -1;
    ps->in_fd = -1;
    ps->out_fd = -1;
    Val res = ta_resource_new(p, ps, proc_dtor);
    HeapResource *hr = val_get_resource(res);

    int in_pipe[2], out_pipe[2];
    if (pipe(in_pipe) != 0) {
        int err = errno;
        ta_resource_release(hr);
        proc_free_argv(av);
        return val_int(-err);
    }
    if (pipe(out_pipe) != 0) {
        int err = errno;
        close(in_pipe[0]);
        close(in_pipe[1]);
        ta_resource_release(hr);
        proc_free_argv(av);
        return val_int(-err);
    }

#ifdef __APPLE__
    pthread_mutex_lock(&inherit_lock);
#endif
    pid_t pid = fork();
#ifdef __APPLE__
    if (pid != 0)
        pthread_mutex_unlock(&inherit_lock);
#endif
    if (pid < 0) {
        int err = errno;
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        ta_resource_release(hr);
        proc_free_argv(av);
        return val_int(-err);
    }
    if (pid == 0) {
        /* child: wire the pipes onto stdio, force them BLOCKING (they
         * share their open-file description with the parent's ends —
         * see the header comment), then exec. After execv fails there
         * is nothing left to do but _exit; keep to async-signal-safe
         * calls (post-fork in a threaded program). */
        dup2(in_pipe[0], 0);
        dup2(out_pipe[1], 1);
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        fcntl(0, F_SETFL, 0);
        fcntl(1, F_SETFL, 0);
        /* New process group (pgid == pid) so the parent can signal the
         * whole tree with kill(-pid, sig). Parent repeats setpgid to
         * close the fork/exec race; both failures are harmless here. */
        setpgid(0, 0);
        execv(cmd, av);
        _exit(127);
    }

    /* parent: keep only the far ends, flip THEM non-blocking. These are
     * different open-file descriptions from the child's dup'd stdio, so
     * the child stays blocking (fork ordering: the child already dup2'd
     * + reset its own fds). */
    close(in_pipe[0]);
    close(out_pipe[1]);
    (void)setpgid(pid, pid); /* race-proof the child's setpgid(0,0) */
    fcntl(in_pipe[1], F_SETFL, fcntl(in_pipe[1], F_GETFL) | O_NONBLOCK);
    fcntl(out_pipe[0], F_SETFL, fcntl(out_pipe[0], F_GETFL) | O_NONBLOCK);

    ps->pid = pid;
    ps->in_fd = in_pipe[1];
    ps->out_fd = out_pipe[0];
    proc_free_argv(av);
    return res;
}

static Val process_raw_stdin_w(VM *vm, Proc *p, Val *args, int nargs) {
    HeapResource *r;
    int st = ta_resource_open(args[0], p, &r, -1);
    if (st < 0)
        return val_int(st);
    return val_int(((ChildState *)r->res->ptr)->in_fd);
}

static Val process_raw_stdout_r(VM *vm, Proc *p, Val *args, int nargs) {
    HeapResource *r;
    int st = ta_resource_open(args[0], p, &r, -1);
    if (st < 0)
        return val_int(st);
    return val_int(((ChildState *)r->res->ptr)->out_fd);
}

static Val process_raw_exited(VM *vm, Proc *p, Val *args, int nargs) {
    HeapResource *r;
    int st = ta_resource_open(args[0], p, &r, -1);
    if (st < 0)
        return val_int(st);
    pid_t pid = ((ChildState *)r->res->ptr)->pid;
    if (pid <= 0)
        return val_int(-1);
    siginfo_t info = {0};
    do {
        st = waitid(P_PID, (id_t)pid, &info, WEXITED | WNOHANG | WNOWAIT);
    } while (st < 0 && errno == EINTR);
    return val_int(st < 0 ? -1 : info.si_pid == pid);
}

/* Reap and release without holding a spawn lock. When checking the group,
 * probe only the pgid of this just-reaped child and never signal it. */
static int process_reap(Proc *p, Val handle, bool check_group) {
    HeapResource *r;
    int st = ta_resource_open(handle, p, &r, -1);
    if (st < 0)
        return st;
    ChildState *ps = (ChildState *)r->res->ptr;
    if (ps->pid < 0)
        return -1;
    pid_t pid = ps->pid;
    ps->pid = -1;
    if (ps->in_fd >= 0) {
        close(ps->in_fd);
        ps->in_fd = -1;
    }
    if (ps->out_fd >= 0) {
        close(ps->out_fd);
        ps->out_fd = -1;
    }
    ta_resource_release(r);
    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0)
        return -1;
    if (check_group) {
        /* Allow dying members to disappear after reaping the leader.
         * macOS may briefly return EPERM; only ESRCH confirms closure. */
        for (int i = 0;; i++) {
            if (kill(-pid, 0) < 0 && errno == ESRCH)
                break;
            if (i == 50)
                return -3;
            const struct timespec pause = {0, 20 * 1000 * 1000};
            nanosleep(&pause, NULL);
        }
    }
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    if (check_group && WIFSIGNALED(status))
        return 256 + WTERMSIG(status);
    return -1;
}

static Val process_raw_wait(VM *vm, Proc *p, Val *args, int nargs) {
    return val_int(process_reap(p, args[0], false));
}

static Val process_raw_wait_group(VM *vm, Proc *p, Val *args, int nargs) {
    return val_int(process_reap(p, args[0], true));
}

/* Not-yet-waited cleanup: close both pipes + graceful reap (no signal,
 * the child exits on its own — v1 contract), then release. Idempotent for
 * every alias of the handle (release clears the header's payload pointer);
 * a stale copy — owned by another actor — returns -2 and can never close
 * the receiver's pipes or reap the receiver's child. */
static Val process_raw_close(VM *vm, Proc *p, Val *args, int nargs) {
    HeapResource *r;
    /* closed_code = 1: double close / wait-then-close is a successful close. */
    int st = ta_resource_open(args[0], p, &r, 1);
    if (st != 0)
        return val_int(st);
    ChildState *ps = (ChildState *)r->res->ptr;
    pid_t pid = ps->pid;
    if (ps->in_fd >= 0) {
        vm_close_fd(vm, ps->in_fd);
        ps->in_fd = -1;
    }
    if (ps->out_fd >= 0) {
        vm_close_fd(vm, ps->out_fd);
        ps->out_fd = -1;
    }
    ps->pid = -1;
    ta_resource_release(r); /* frees the state */
    if (pid != -1) {
        int status = 0;
        waitpid(pid, &status, 0); /* blocks until the child exits on its own */
    }
    return val_int(1);
}

/* Close the parent's write end of the child's stdin pipe so the child
 * sees eof. The pipe fds belong to the module (see the header
 * comment), so this is the ONLY way to signal eof — a net.close() on
 * the borrowed fd would close a number the module still tracks.
 * Returns 1 on success, -1 when stdin is already closed / released. */
static Val process_raw_close_stdin(VM *vm, Proc *p, Val *args, int nargs) {
    HeapResource *r;
    int st = ta_resource_open(args[0], p, &r, -1);
    if (st < 0)
        return val_int(st);
    ChildState *ps = (ChildState *)r->res->ptr;
    if (ps->in_fd < 0)
        return val_int(-1);
    int fd = ps->in_fd;
    ps->in_fd = -1;
    vm_close_fd(vm, fd);
    return val_int(1);
}

/* Expose the child pid and signal its whole (already isolated) process
 * group. No new state: both read the same ChildState the existing
 * wait/close paths own, so -1 / -2 keep their established meanings. */
static Val process_raw_pid(VM *vm, Proc *p, Val *args, int nargs) {
    HeapResource *r;
    int st = ta_resource_open(args[0], p, &r, -1);
    if (st < 0)
        return val_int(st);
    return val_int(((ChildState *)r->res->ptr)->pid);
}

static Val process_raw_kill_tree(VM *vm, Proc *p, Val *args, int nargs) {
    HeapResource *r;
    int st = ta_resource_open(args[0], p, &r, -1);
    if (st < 0)
        return val_int(st);
    pid_t pid = ((ChildState *)r->res->ptr)->pid;
    if (pid <= 0 || !val_is_int(args[1]))
        return val_int(-1);
    return val_int(kill(-pid, val_get_int(args[1])) == 0 ? 0 : -1);
}

/* Detached launches do not have a VM resource. A pre-started reaper owns
 * waitpid while the VM is alive. It references no VM or actor state. */
#if defined(__APPLE__)
#define HAVE_DETACHED_SPAWN 1
#elif defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 34)
#define HAVE_DETACHED_SPAWN 1
#endif
#endif

#ifdef HAVE_DETACHED_SPAWN
typedef struct {
    pthread_mutex_t lock;
    pid_t pid;
} DetachedReap;

static void *proc_reap_detached(void *arg) {
    DetachedReap *reap = arg;
    pthread_mutex_lock(&reap->lock);
    pid_t pid = reap->pid;
    pthread_mutex_unlock(&reap->lock);
    pthread_mutex_destroy(&reap->lock);
    free(reap);
    if (pid > 0) {
        while (waitpid(pid, NULL, 0) == -1 && errno == EINTR) {
        }
    }
    return NULL;
}

extern char **environ;

static pid_t proc_spawn_detached(char **argv, const posix_spawn_file_actions_t *actions,
                                 const posix_spawnattr_t *attrs) {
    DetachedReap *reap = malloc(sizeof *reap);
    if (!reap)
        return -ENOMEM;
    int err = pthread_mutex_init(&reap->lock, NULL);
    if (err != 0) {
        free(reap);
        return -err;
    }
    pthread_attr_t thread_attrs;
    err = pthread_attr_init(&thread_attrs);
    if (err == 0) {
        pthread_mutex_lock(&reap->lock);
        pthread_t thread;
        err = pthread_attr_setdetachstate(&thread_attrs, PTHREAD_CREATE_DETACHED);
        if (err == 0)
            err = pthread_create(&thread, &thread_attrs, proc_reap_detached, reap);
        pthread_attr_destroy(&thread_attrs);
        if (err == 0) {
            pid_t pid;
            err = posix_spawn(&pid, argv[0], actions, attrs, argv, environ);
            reap->pid = err == 0 ? pid : -1;
            pthread_mutex_unlock(&reap->lock);
            return err == 0 ? pid : -err;
        }
        pthread_mutex_unlock(&reap->lock);
    }
    pthread_mutex_destroy(&reap->lock);
    free(reap);
    return -err;
}

static pid_t proc_launch_detached(const char *cwd, char **argv, int input) {
    posix_spawnattr_t attrs;
    posix_spawn_file_actions_t actions;
    int rc = posix_spawnattr_init(&attrs);
    if (rc != 0)
        return -rc;
    rc = posix_spawn_file_actions_init(&actions);
    if (rc != 0) {
        posix_spawnattr_destroy(&attrs);
        return -rc;
    }
    short flags = POSIX_SPAWN_SETSID | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
#ifdef __APPLE__
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    sigset_t empty, defaults;
    sigemptyset(&empty);
    sigfillset(&defaults);
    sigdelset(&defaults, SIGKILL);
    sigdelset(&defaults, SIGSTOP);
    pid_t pid = -rc;
    if (rc == 0)
        rc = posix_spawnattr_setflags(&attrs, flags);
    if (rc == 0)
        rc = posix_spawnattr_setsigmask(&attrs, &empty);
    if (rc == 0)
        rc = posix_spawnattr_setsigdefault(&attrs, &defaults);
    if (rc == 0)
        rc = posix_spawn_file_actions_addchdir_np(&actions, cwd);
    if (rc == 0)
        rc = input < 0 ? posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0)
                       : posix_spawn_file_actions_adddup2(&actions, input, 0);
    if (rc == 0)
        rc = posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0);
    if (rc == 0)
        rc = posix_spawn_file_actions_adddup2(&actions, 1, 2);
#ifndef __APPLE__
    if (rc == 0)
        rc = posix_spawn_file_actions_addclosefrom_np(&actions, 3);
#endif
    if (rc == 0)
        pid = proc_spawn_detached(argv, &actions, &attrs);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attrs);
    return pid;
}

static int proc_detached_pipe(int fds[2]) {
#ifdef __APPLE__
    pthread_mutex_lock(&inherit_lock);
    int rc = pipe(fds);
    if (rc != 0) {
        rc = -errno;
    } else if (fcntl(fds[0], F_SETFD, FD_CLOEXEC) != 0 || fcntl(fds[1], F_SETFD, FD_CLOEXEC) != 0) {
        int err = errno;
        close(fds[0]);
        close(fds[1]);
        rc = -err;
    }
    pthread_mutex_unlock(&inherit_lock);
    return rc;
#else
    int rc = pipe2(fds, O_CLOEXEC);
    return rc == 0 ? 0 : -errno;
#endif
}
#endif

static Val process_launch_detached(VM *vm, Proc *p, Val *args, bool pipe_input) {
#ifdef HAVE_DETACHED_SPAWN
    if (!val_is_string(args[0]) || !val_is_string(args[2]))
        return val_int(-EINVAL);
    HeapString *cmd = val_get_string(args[0]);
    HeapString *cwd = val_get_string(args[2]);
    if (cmd->len == 0 || cmd->data[0] != '/' || memchr(cmd->data, 0, cmd->len) || cwd->len == 0 ||
        cwd->data[0] != '/' || memchr(cwd->data, 0, cwd->len))
        return val_int(-EINVAL);
    for (Val node = args[1]; val_is_pair(node); node = val_get_cdr(node)) {
        Val arg = val_get_car(node);
        if (!val_is_string(arg))
            return val_int(-EINVAL);
        HeapString *text = val_get_string(arg);
        if (memchr(text->data, 0, text->len))
            return val_int(-EINVAL);
    }
    char **argv = proc_build_argv(vm, args[0], args[1]);
    if (!argv)
        return val_int(-ENOMEM); /* types pre-checked above, so NULL is OOM */
    int fds[2] = {-1, -1};
    int rc = pipe_input ? proc_detached_pipe(fds) : 0;
    if (rc != 0) {
        proc_free_argv(argv);
        return val_int(rc);
    }
    pid_t pid;
    if (!pipe_input || io_fd_set_nonblocking(fds[1]) == 0) {
        pid = proc_launch_detached(cwd->data, argv, fds[0]);
    } else {
        int err = errno;
        pid = -err;
    }
    proc_free_argv(argv);
    if (!pipe_input)
        return val_int(pid);
    close(fds[0]);
    if (pid < 0) {
        close(fds[1]);
        return val_int(pid);
    }
    return ta_resource_new(p, io_fd_create(fds[1], vm), io_fd_dtor);
#else
    return val_int(-1);
#endif
}

static Val process_raw_launch_detached(VM *vm, Proc *p, Val *args, int nargs) {
    return process_launch_detached(vm, p, args, false);
}

static Val process_raw_launch_detached_stdin(VM *vm, Proc *p, Val *args, int nargs) {
    return process_launch_detached(vm, p, args, true);
}

/* errno_str(code) -> String: readable text for a positive errno value
 * (e.g. what a -errno spawn failure carried back). Int -1 for code <= 0. */
static Val process_raw_errno_str(VM *vm, Proc *p, Val *args, int nargs) {
    int code = val_get_int(args[0]);
    if (code <= 0)
        return val_int(-1);
    const char *text = strerror(code);
    return val_string(p, text, (int)strlen(text));
}

static TaFunc process_funcs[] = {
    {"raw_run", process_raw_run, 2},
    {"raw_launch_detached", process_raw_launch_detached, 3},
    {"raw_launch_detached_stdin", process_raw_launch_detached_stdin, 3},
    {"raw_stdin_w", process_raw_stdin_w, 1},
    {"raw_stdout_r", process_raw_stdout_r, 1},
    {"raw_wait", process_raw_wait, 1},
    {"raw_wait_group", process_raw_wait_group, 1},
    {"raw_exited", process_raw_exited, 1},
    {"raw_close", process_raw_close, 1},
    {"raw_close_stdin", process_raw_close_stdin, 1},
    {"raw_pid", process_raw_pid, 1},
    {"raw_kill_tree", process_raw_kill_tree, 2},
    {"raw_errno_str", process_raw_errno_str, 1},
    {NULL, NULL, 0}};

/* Dynamic module entry: dlsym("vm_load_self") after dlopen (main.c link_unit). */
void vm_load_self(VM *vm) {
    vm_register_module(vm, "process", process_funcs,
                       sizeof process_funcs / sizeof process_funcs[0] - 1);
}
