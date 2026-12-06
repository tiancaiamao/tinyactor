/*
 * net.c — Network C module for TinyActor VM
 *
 * Non-blocking TCP sockets: listen, accept, read, write, close.
 * On EAGAIN/EWOULDBLOCK, calls vm_watch_fd() + vm_yield() to
 * suspend the current actor cleanly (no magic return value).
 *
 * net_connect (issue #29) is fully non-blocking end-to-end and returns
 * distinguishable error symbols:
 *
 *   stage 1 — DNS: numeric-IP fast path (inet_pton), otherwise a per-VM
 *             single resolver thread resolves the hostname and wakes the
 *             actor through a wake pipe (vm_watch_fd + vm_yield). The
 *             overall connect deadline (timeout_ms) applies to this phase
 *             too, so a hung getaddrinfo returns 'timeout instead of
 *             suspending the actor indefinitely.
 *   stage 2 — non-blocking connect(): EINPROGRESS registers the socket in
 *             a per-VM connects table (keyed by proc pid) and waits on
 *             POLLOUT; the I/O poller also wakes the actor at its deadline.
 *             Stage 2 inherits the stage-1 overall deadline (remaining
 *             budget), so DNS + connect together never exceed timeout_ms
 *             by more than one poll cycle.
 *   stage 3 — completion: on re-entry the connects table entry decides —
 *             deadline passed -> 'timeout, SO_ERROR==0 -> fd, else
 *             'refused / 'error.
 *
 * Return contract:
 *   success  -> fd (int, as before)
 *   in flight-> nil (the actor is suspended; TA retries like net_read)
 *   failure  -> 'dns_error (getaddrinfo EAI_*) / 'refused (ECONNREFUSED)
 *               / 'timeout (deadline exceeded) / 'error (other errno)
 *
 * Hard-failure errno (net.errno()): every terminal failure path that
 * carries a real syscall errno (all -1 returns, plus connect's
 * 'refused / 'error) stores it in the calling proc's last_errno field,
 * which net.errno() reads back. DNS and deadline paths carry no errno —
 * they are reported through their symbols only.
 *
 * Lazy C dylib（lib/net.dylib）：不经 main.c 静态注册，首个 net.* 引用
 * 触发 find_cfunc_autoload → dlopen → vm_load_self → vm_register_module
 * ("net")——lib/file.dylib 同款。`import net` 因此不再走 host-module
 * no-op，而是装载 lib/net.ta（见该文件的分工说明）。
 */

/*
 * Linux requires _POSIX_C_SOURCE for clock_gettime/CLOCK_MONOTONIC,
 * getaddrinfo and struct addrinfo under -std=c99; macOS exposes them by
 * default, which is why the build only breaks on Linux. On Apple, keep
 * BSD constants (e.g. INADDR_LOOPBACK) visible that _POSIX_C_SOURCE
 * would otherwise hide. Must come before any #include.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "ta.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define NET_CONNECT_DEFAULT_TIMEOUT_MS 10000

/* ============================================================
 * Per-VM connect/DNS registry
 *
 * The C functions themselves are stateless; progress across yields is
 * tracked in a per-VM registry keyed by proc pid (an actor runs
 * sequentially, so at most one connect is in flight per pid). The
 * registry is process-lifetime: the host runs one VM per process and the
 * resolver thread outlives the run loop, so entries are reclaimed by process
 * exit rather than explicit teardown.
 * ============================================================ */

typedef struct NetResolve {
    int pid;
    char *host; /* strdup'd, owned by this entry */
    int port;
    int pipe_r, pipe_w;  /* wake pipe: resolver writes, worker polls read end */
    int state;           /* 0=queued 1=in-progress 2=done */
    int cancelled;       /* 1 = the worker timed out while getaddrinfo was
                            running; the resolver owns the entry and must
                            free it (result + struct) when it returns */
    int64_t deadline_ms; /* overall connect deadline, DNS phase included */
    int eai_err;         /* getaddrinfo EAI_* when done+failed, else 0 */
    struct addrinfo *ai; /* getaddrinfo result when done+ok; worker frees */
    struct NetResolve *next;
} NetResolve;

typedef struct NetConnect {
    int pid;
    int fd;
    int64_t deadline_ms; /* monotonic ms */
    struct NetConnect *next;
} NetConnect;

/* read_timeout 等待项：pid 键控的重入检测（同 connects 表的模式）。
 * entry 只在「本 actor 正挂在这个 fd 的 POLLIN 上」期间存在：
 *   - 新调用（无 entry）：read 就绪则返回数据；EAGAIN 则登记 entry、
 *     设 wait_deadline_ms、挂起。
 *   - 重入（有 entry，fd 可读或 deadline 到）：先摘除 entry；deadline 已过
 *     返回 'timeout，否则重试 read（可能再次 EAGAIN → 重新登记挂起）。
 * 与 connects 表同樣不清理 actor 死亡残留（pid 复用窗口同 connects）。 */
typedef struct NetReadWait {
    int pid;
    int fd;
    int64_t deadline_ms; /* monotonic ms */
    struct NetReadWait *next;
} NetReadWait;

/* accept_after 等待项：与 read_waits 同构，POLLIN 挂起时按 pid 记录
 * deadline；poller 到点唤醒 actor，重入时返回 nil（终态超时）。 */
typedef struct NetAcceptWait {
    int pid;
    int fd;
    int64_t deadline_ms;
    struct NetAcceptWait *next;
} NetAcceptWait;

/* write_timeout 等待项：与 read_waits 同构，POLLOUT 挂起时按 pid 记录
 * deadline；poller 在 deadline 到点唤醒 actor，重入时返回 'timeout。 */
typedef struct NetWriteWait {
    int pid;
    int fd;
    int64_t deadline_ms;
    struct NetWriteWait *next;
} NetWriteWait;

typedef struct NetState {
    VM *vm;
    pthread_mutex_t lock;
    pthread_cond_t resolve_cond;
    pthread_t resolver;
    int resolver_started;
    NetResolve *resolve_queue; /* queued DNS requests (FIFO) */
    NetResolve *resolve_tail;
    NetResolve *in_flight;       /* dequeued by the resolver, getaddrinfo running */
    NetResolve *resolves;        /* done requests awaiting worker pickup */
    NetConnect *connects;        /* in-progress non-blocking connects */
    NetReadWait *read_waits;     /* suspended reads with a deadline */
    NetAcceptWait *accept_waits; /* suspended accepts with a deadline */
    NetWriteWait *write_waits;   /* suspended writes with a deadline */
    struct NetState *next;

} NetState;

static NetState *g_net_states = NULL;
static pthread_mutex_t g_net_lock = PTHREAD_MUTEX_INITIALIZER;

static void set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0)
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static Val net_sym(VM *vm, const char *name) {
    int idx = vm_intern_symbol(vm, name);
    return val_symbol((uint32_t)idx);
}

/* ---- AF_UNIX helpers ----------------------------------------------------
 * sun_path 的容量是平台常量（macOS 104，Linux 108）。超过就先报
 * ENAMETOOLONG，避免静默截断成另一个路径——「路径即身份」不能截断。 */
static int net_unix_addr(struct sockaddr_un *addr, const char *path) {
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(addr->sun_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    memcpy(addr->sun_path, path, len + 1);
    return 0;
}

/* UDS 失败信号：符号用于 match，errno 仍写回 p->last_errno 供诊断。 */
static Val net_unix_error(VM *vm, Proc *p, int err) {
    p->last_errno = err;
    switch (err) {
    case ENAMETOOLONG:
        return net_sym(vm, "path_too_long");
    case ENOENT:
        return net_sym(vm, "no_dir");
    case EACCES:
    case EPERM:
        return net_sym(vm, "denied");
    case EADDRINUSE:
        return net_sym(vm, "in_use");
    case ECONNREFUSED:
        return net_sym(vm, "refused");
    default:
        return net_sym(vm, "error");
    }
}

/* Look up (or lazily create) the per-VM NetState. Never freed — see the
 * registry comment above. */
static NetState *get_net_state(VM *vm) {
    pthread_mutex_lock(&g_net_lock);
    for (NetState *ns = g_net_states; ns; ns = ns->next) {
        if (ns->vm == vm) {
            pthread_mutex_unlock(&g_net_lock);
            return ns;
        }
    }
    NetState *ns = calloc(1, sizeof(NetState));
    if (ns) {
        ns->vm = vm;
        pthread_mutex_init(&ns->lock, NULL);
        pthread_cond_init(&ns->resolve_cond, NULL);
        ns->next = g_net_states;
        g_net_states = ns;
    }
    pthread_mutex_unlock(&g_net_lock);
    return ns;
}

/* ============================================================
 * Resolver thread — one per VM, created lazily on the first hostname
 * connect. Resolves queued hostnames with blocking getaddrinfo() on its
 * own thread (workers never block), then hands the result to the worker
 * through the resolves list + a byte on the request's wake pipe.
 * ============================================================ */

static void *net_resolver_thread(void *arg) {
    NetState *ns = (NetState *)arg;
    /* SIGPIPE is ignored process-wide (vm_load_self, issue #323).
     * This matters here: a worker may die while its DNS request is in
     * flight, leaving this thread writing to a readerless wake pipe —
     * the write fails with EPIPE instead of killing the process. */
    for (;;) {
        pthread_mutex_lock(&ns->lock);
        while (!ns->resolve_queue)
            pthread_cond_wait(&ns->resolve_cond, &ns->lock);
        NetResolve *r = ns->resolve_queue;
        ns->resolve_queue = r->next;
        if (!ns->resolve_queue)
            ns->resolve_tail = NULL;
        r->next = NULL;
        r->state = 1; /* in-progress; from here on the resolver owns r */
        r->next = ns->in_flight;
        ns->in_flight = r;
        pthread_mutex_unlock(&ns->lock);

        struct addrinfo hints;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET; /* IPv4 only (issue #29 scope) */
        hints.ai_socktype = SOCK_STREAM;
        char portstr[16];
        snprintf(portstr, sizeof(portstr), "%d", r->port);
        r->eai_err = getaddrinfo(r->host, portstr, &hints, &r->ai);

        pthread_mutex_lock(&ns->lock);
        /* Unlink r from in_flight (only the resolver removes entries). */
        NetResolve **pp = &ns->in_flight;
        while (*pp) {
            if (*pp == r) {
                *pp = r->next;
                break;
            }
            pp = &(*pp)->next;
        }
        r->next = NULL;
        if (r->cancelled) {
            /* The worker timed out while getaddrinfo was running and
             * closed the pipes; the worker must not free this entry.
             * Drop the result and the entry here. */
            pthread_mutex_unlock(&ns->lock);
            if (r->ai)
                freeaddrinfo(r->ai);
            free(r->host);
            free(r);
            continue; /* skip the pipe write */
        }
        r->state = 2; /* done */
        r->next = ns->resolves;
        ns->resolves = r;
        pthread_mutex_unlock(&ns->lock);

        char b = 'R';
        if (write(r->pipe_w, &b, 1) < 0) {
            /* Reader gone (proc died): the entry leaks until process exit
             * (registry is process-lifetime) and pipe_w is closed then. */
        }
    }
    return NULL;
}

/* Caller must hold ns->lock. */
static NetResolve *net_resolve_find(NetState *ns, int pid) {
    for (NetResolve *r = ns->resolves; r; r = r->next)
        if (r->pid == pid)
            return r;
    return NULL;
}

/* Caller must hold ns->lock. */
static void net_resolve_remove(NetState *ns, NetResolve *target) {
    NetResolve **pp = &ns->resolves;
    while (*pp) {
        if (*pp == target) {
            *pp = target->next;
            return;
        }
        pp = &(*pp)->next;
    }
}

/* Caller must hold ns->lock. Returns the not-yet-done DNS entry for pid
 * (still queued, or already dequeued and being resolved), or NULL. Sets
 * *inflight to 1 when the resolver owns the entry (getaddrinfo running),
 * 0 when it is still in the FIFO queue and the worker owns it. */
static NetResolve *net_resolve_find_pending(NetState *ns, int pid, int *inflight) {
    for (NetResolve *r = ns->resolve_queue; r; r = r->next)
        if (r->pid == pid) {
            *inflight = 0;
            return r;
        }
    for (NetResolve *r = ns->in_flight; r; r = r->next)
        if (r->pid == pid) {
            *inflight = 1;
            return r;
        }
    return NULL;
}

/* Caller must hold ns->lock. Unlink r (which must be in resolve_queue)
 * and fix the tail pointer. */
static void net_resolve_unlink_queue(NetState *ns, NetResolve *r) {
    NetResolve **pp = &ns->resolve_queue;
    while (*pp) {
        if (*pp == r) {
            *pp = r->next;
            break;
        }
        pp = &(*pp)->next;
    }
    r->next = NULL;
    if (ns->resolve_tail == r) {
        NetResolve *t = ns->resolve_queue;
        while (t && t->next)
            t = t->next;
        ns->resolve_tail = t;
    }
}

/* ============================================================
 * Stage 3 — completion of a non-blocking connect (POLLOUT or deadline
 * wake re-entry). Consumes the connects-table entry on every terminal
 * path (success, timeout, refused, error) so nothing leaks.
 * ============================================================ */

static Val net_connect_finish(VM *vm, Proc *p, NetState *ns, int *handled) {
    *handled = 0;
    pthread_mutex_lock(&ns->lock);
    NetConnect **pp = &ns->connects;
    while (*pp) {
        NetConnect *e = *pp;
        if (e->pid == p->pid) {
            *handled = 1;
            if (mono_now_ms() > e->deadline_ms) {
                *pp = e->next;
                pthread_mutex_unlock(&ns->lock);
                close(e->fd);
                free(e);
                atomic_store(&p->wait_deadline_ms, -1);
                return net_sym(vm, "timeout");
            }
            int err = 0;
            socklen_t len = sizeof(err);
            if (getsockopt(e->fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0)
                err = errno;
            if (err == 0) {
                *pp = e->next;
                int fd = e->fd;
                pthread_mutex_unlock(&ns->lock);
                free(e);
                atomic_store(&p->wait_deadline_ms, -1);
                return val_int(fd);
            }
            if (err == ECONNREFUSED) {
                *pp = e->next;
                p->last_errno = err;
                pthread_mutex_unlock(&ns->lock);
                close(e->fd);
                free(e);
                atomic_store(&p->wait_deadline_ms, -1);
                return net_sym(vm, "refused");
            }
            if (err == EINPROGRESS || err == EALREADY) {
                /* Spurious POLLOUT before the handshake finished — keep
                 * waiting on the same socket and deadline. */
                pthread_mutex_unlock(&ns->lock);
                vm_watch_fd(vm, p, e->fd, POLLOUT);
                atomic_store(&p->wait_deadline_ms, e->deadline_ms);
                vm_yield(vm, p);
                return val_nil();
            }
            /* Any other error (ECONNRESET, ETIMEDOUT, ENETUNREACH, ...) */
            *pp = e->next;
            p->last_errno = err;
            pthread_mutex_unlock(&ns->lock);
            close(e->fd);
            free(e);
            atomic_store(&p->wait_deadline_ms, -1);
            return net_sym(vm, "error");
        }
        pp = &e->next;
    }
    pthread_mutex_unlock(&ns->lock);
    return val_nil();
}

/* ============================================================
 * Stage 2 — non-blocking connect() against a resolved sockaddr.
 *
 * overall_deadline_ms is the absolute monotonic deadline for the whole
 * connect operation (DNS phase included). For the numeric-IP fast path
 * the caller passes now + timeout_ms; after DNS it passes the done
 * entry's r->deadline_ms, i.e. the remaining budget, so the connect
 * phase does NOT restart the clock — DNS + connect together stay within
 * the original timeout_ms (+ one poll cycle).
 * ============================================================ */

static Val net_connect_sockaddr(VM *vm, Proc *p, const struct sockaddr *sa, socklen_t salen,
                                int64_t overall_deadline_ms, NetState *ns) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        p->last_errno = errno;
        return net_sym(vm, "error");
    }
    set_nonblocking(fd);

    if (connect(fd, sa, salen) == 0)
        return val_int(fd); /* connected immediately (loopback) */

    if (errno == EINPROGRESS || errno == EALREADY) {
        NetConnect *e = malloc(sizeof(NetConnect));
        if (!e) {
            close(fd);
            return net_sym(vm, "error");
        }
        e->pid = p->pid;
        e->fd = fd;
        e->deadline_ms = overall_deadline_ms;
        pthread_mutex_lock(&ns->lock);
        e->next = ns->connects;
        ns->connects = e;
        pthread_mutex_unlock(&ns->lock);
        vm_watch_fd(vm, p, fd, POLLOUT);
        atomic_store(&p->wait_deadline_ms, e->deadline_ms);
        vm_yield(vm, p);
        return val_nil();
    }

    if (errno == EISCONN)
        return val_int(fd); /* already connected */

    int e = errno;
    p->last_errno = e;
    close(fd);
    if (e == ECONNREFUSED)
        return net_sym(vm, "refused");
    return net_sym(vm, "error");
}

/* ============================================================
 * Stage 1 (slow path) — enqueue a DNS request and wait on its wake pipe.
 * ============================================================ */

static Val net_connect_dns_enqueue(VM *vm, Proc *p, const char *host, int port, int64_t timeout_ms,
                                   NetState *ns) {
    NetResolve *r = calloc(1, sizeof(NetResolve));
    if (!r)
        return net_sym(vm, "error");
    int pipefd[2];
    if (pipe(pipefd) < 0) {
        free(r);
        return net_sym(vm, "error");
    }
    r->pid = p->pid;
    r->host = strdup(host);
    r->port = port;
    r->pipe_r = pipefd[0];
    r->pipe_w = pipefd[1];
    r->state = 0;
    r->cancelled = 0;
    /* The deadline covers the whole connect, DNS included: a hung
     * getaddrinfo must not suspend the actor past timeout_ms. */
    r->deadline_ms = mono_now_ms() + timeout_ms;
    if (!r->host) {
        close(pipefd[0]);
        close(pipefd[1]);
        free(r);
        return net_sym(vm, "error");
    }

    pthread_mutex_lock(&ns->lock);
    if (ns->resolve_tail)
        ns->resolve_tail->next = r;
    else
        ns->resolve_queue = r;
    ns->resolve_tail = r;
    if (!ns->resolver_started) {
        ns->resolver_started = 1;
        if (pthread_create(&ns->resolver, NULL, net_resolver_thread, ns) != 0) {
            ns->resolver_started = 0;
            /* roll back the enqueue */
            if (ns->resolve_queue == r) {
                ns->resolve_queue = r->next;
                if (!ns->resolve_queue)
                    ns->resolve_tail = NULL;
            } else {
                NetResolve *prev = ns->resolve_queue;
                while (prev && prev->next != r)
                    prev = prev->next;
                if (prev)
                    prev->next = r->next;
                if (ns->resolve_tail == r)
                    ns->resolve_tail = prev;
            }
            pthread_mutex_unlock(&ns->lock);
            close(pipefd[0]);
            close(pipefd[1]);
            free(r->host);
            free(r);
            return net_sym(vm, "error");
        }
    }
    pthread_cond_signal(&ns->resolve_cond);
    pthread_mutex_unlock(&ns->lock);

    vm_watch_fd(vm, p, pipefd[0], POLLIN);
    /* Deadline wake during DNS: bounds the whole connect, not just the
     * TCP handshake, so a hung getaddrinfo cannot suspend this actor
     * forever (or stall every later hostname connect behind it). */
    atomic_store(&p->wait_deadline_ms, r->deadline_ms);
    vm_wake_poller(vm);
    vm_yield(vm, p);
    return val_nil();
}

/* ============================================================
 * net_connect — three-stage non-blocking connect. Registered twice:
 * "connect" (2 args, default timeout) and "connect_timeout" (3 args).
 * ============================================================ */

static Val net_connect(VM *vm, Proc *p, Val *args, int nargs) {
    int pid = p->pid;
    NetState *ns = get_net_state(vm);
    if (!ns)
        return val_int(-1);

    /* Parse args. On a yield re-entry the VM replays the same args, so
     * host/port/timeout are identical to the original call. */
    if (nargs < 2 || !val_is_string(args[0]) || !val_is_int(args[1]))
        return val_int(-1);
    HeapString *host = val_get_string(args[0]);
    int port = (int)val_get_int(args[1]);
    int64_t timeout_ms = NET_CONNECT_DEFAULT_TIMEOUT_MS;
    if (nargs >= 3 && val_is_int(args[2])) {
        int64_t t = val_get_int(args[2]);
        if (t > 0)
            timeout_ms = t;
    }

    /* Clear any stale deadline from a previous wait (fresh entry point). */
    atomic_store(&p->wait_deadline_ms, -1);

    /* ---- Stage 1 re-entry: a DNS resolution for this pid finished or
     * timed out? ---- */
    pthread_mutex_lock(&ns->lock);
    NetResolve *r = net_resolve_find(ns, pid); /* done list */
    int64_t now = mono_now_ms();
    if (r) {
        if (now > r->deadline_ms) {
            /* The DNS finished, but the overall deadline has already
             * passed — treat the whole connect as timed out, matching the
             * stage-3 '> deadline' rule. */
            struct addrinfo *ai = r->ai;
            int pipe_r = r->pipe_r, pipe_w = r->pipe_w;
            net_resolve_remove(ns, r);
            free(r->host);
            free(r);
            pthread_mutex_unlock(&ns->lock);
            if (pipe_r >= 0)
                close(pipe_r);
            if (pipe_w >= 0)
                close(pipe_w);
            if (p->wait_fd == pipe_r)
                p->wait_fd = -1;
            if (ai)
                freeaddrinfo(ai);
            atomic_store(&p->wait_deadline_ms, -1);
            return net_sym(vm, "timeout");
        }
        int eai = r->eai_err;
        struct addrinfo *ai = r->ai;
        int pipe_r = r->pipe_r, pipe_w = r->pipe_w;
        /* The overall deadline (enqueue + timeout_ms) is the remaining
         * budget for stage 2: pass it through so the connect phase does
         * not restart the clock with a fresh timeout_ms. */
        int64_t overall_deadline_ms = r->deadline_ms;
        net_resolve_remove(ns, r);
        free(r->host);
        free(r);
        pthread_mutex_unlock(&ns->lock);

        if (pipe_r >= 0)
            close(pipe_r);
        if (pipe_w >= 0)
            close(pipe_w);
        if (p->wait_fd == pipe_r)
            p->wait_fd = -1;

        if (eai != 0) {
            if (ai)
                freeaddrinfo(ai);
            return net_sym(vm, "dns_error");
        }
        Val v = net_connect_sockaddr(vm, p, ai->ai_addr, ai->ai_addrlen, overall_deadline_ms, ns);
        freeaddrinfo(ai);
        return v;
    }

    /* Still pending: either queued (the resolver has not dequeued it yet)
     * or in-flight (the resolver is inside getaddrinfo). If the deadline
     * passed, cancel the request and return 'timeout; otherwise the wake
     * was spurious and we keep waiting on the wake pipe. */
    int inflight = 0;
    NetResolve *rp = net_resolve_find_pending(ns, pid, &inflight);
    if (rp) {
        if (now >= rp->deadline_ms) {
            int pipe_r = rp->pipe_r, pipe_w = rp->pipe_w;
            if (inflight) {
                /* The resolver owns the entry — flag it so it frees the
                 * result and the struct when getaddrinfo returns; we only
                 * close the pipes (worker side). */
                rp->cancelled = 1;
            } else {
                /* Still queued and never dequeued — the worker owns it,
                 * so unlink and free it here. */
                net_resolve_unlink_queue(ns, rp);
                free(rp->host);
                free(rp);
            }
            pthread_mutex_unlock(&ns->lock);
            if (pipe_r >= 0)
                close(pipe_r);
            if (pipe_w >= 0)
                close(pipe_w);
            if (p->wait_fd == pipe_r)
                p->wait_fd = -1;
            atomic_store(&p->wait_deadline_ms, -1);
            return net_sym(vm, "timeout");
        }
        /* Within the deadline: re-arm the pipe wait and yield again. This
         * also guards against falling through to the fresh-call path and
         * double-enqueuing the same pid. */
        int pipe_r = rp->pipe_r;
        int64_t deadline_ms = rp->deadline_ms;
        pthread_mutex_unlock(&ns->lock);
        vm_watch_fd(vm, p, pipe_r, POLLIN);
        atomic_store(&p->wait_deadline_ms, deadline_ms);
        vm_wake_poller(vm);
        vm_yield(vm, p);
        return val_nil();
    }
    pthread_mutex_unlock(&ns->lock);

    /* ---- Stage 3 re-entry: an in-progress non-blocking connect? ---- */
    {
        int handled = 0;
        Val v = net_connect_finish(vm, p, ns, &handled);
        if (handled)
            return v;
    }

    /* ---- Fresh call ---- */
    /* Fast path: numeric IPv4 — covers every existing caller
     * (e.g. "127.0.0.1") with zero extra cost. */
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host->data, &addr.sin_addr) == 1) {
        return net_connect_sockaddr(vm, p, (struct sockaddr *)&addr, sizeof(addr),
                                    mono_now_ms() + timeout_ms, ns);
    }

    /* Slow path: enqueue DNS resolution and wait on the wake pipe. */
    return net_connect_dns_enqueue(vm, p, host->data, port, timeout_ms, ns);
}

/* net_connect_unix(path[, ms]) -> fd | nil | error symbol
 *
 * 与 TCP connect 共用一个 connects 表（pid 键控）：EINPROGRESS 时挂 POLLOUT
 * 并 yield，重入走 net_connect_finish 用 SO_ERROR 区分成功/'refused/'error。
 * macOS/Linux 上本地 socket 多数立即成功；POLLOUT 作为 UDS 连接完成唤醒点
 * 仍然有效（失败也置 POLLOUT，由 SO_ERROR 判决）。
 */
static Val net_connect_unix(VM *vm, Proc *p, Val *args, int nargs) {
    NetState *ns = get_net_state(vm);
    if (!ns)
        return val_int(-1);
    if (nargs < 1 || !val_is_string(args[0]))
        return val_int(-1);

    int64_t timeout_ms = NET_CONNECT_DEFAULT_TIMEOUT_MS;
    if (nargs >= 2 && val_is_int(args[1])) {
        int64_t t = val_get_int(args[1]);
        if (t > 0)
            timeout_ms = t;
    }
    atomic_store(&p->wait_deadline_ms, -1);

    /* 与 TCP 完全同一套重入判定：进行中连接由 connects 表认领。 */
    {
        int handled = 0;
        Val v = net_connect_finish(vm, p, ns, &handled);
        if (handled)
            return v;
    }

    HeapString *hs = val_get_string(args[0]);
    struct sockaddr_un addr;
    if (net_unix_addr(&addr, hs->data) < 0)
        return net_unix_error(vm, p, errno);

    struct stat st;
    if (lstat(hs->data, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            p->last_errno = EEXIST;
            return net_sym(vm, "not_socket");
        }
    } else {
        return net_unix_error(vm, p, errno); /* ENOENT -> 'no_dir, EACCES -> 'denied */
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return net_unix_error(vm, p, errno);
    set_nonblocking(fd);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0)
        return val_int(fd);

    if (errno == EINPROGRESS || errno == EALREADY) {
        NetConnect *e = malloc(sizeof(NetConnect));
        if (!e) {
            close(fd);
            return net_sym(vm, "error");
        }
        e->pid = p->pid;
        e->fd = fd;
        e->deadline_ms = mono_now_ms() + timeout_ms;
        pthread_mutex_lock(&ns->lock);
        e->next = ns->connects;
        ns->connects = e;
        pthread_mutex_unlock(&ns->lock);
        vm_watch_fd(vm, p, fd, POLLOUT);
        atomic_store(&p->wait_deadline_ms, e->deadline_ms);
        vm_yield(vm, p);
        return val_nil();
    }

    int err = errno;
    close(fd);
    return net_unix_error(vm, p, err);
}

static Val net_close(VM *vm, Proc *p, Val *args, int nargs) {

    int fd = (int)val_get_int(args[0]);
    /* vm_close_fd (not bare close): wake procs parked on this fd so a
     * pending accept/read/write fails with EBADF instead of silently
     * re-arming onto the next open that reuses the fd number (W15-fix5). */
    vm_close_fd(vm, fd);
    return val_nil();
}

/* net.errno() -> int — the calling proc's last net hard-failure errno
 * (0 = no failure yet). Per-proc, not thread-local: a proc that yields on
 * EAGAIN may resume on a different worker thread, but a proc runs on at
 * most one worker at a time, so the Proc field needs no lock and is
 * always read back by the right actor. */
static Val net_errno(VM *vm, Proc *p, Val *args, int nargs) { return val_int(p->last_errno); }

static Val sym_eof(VM *vm) {
    int idx = vm_intern_symbol(vm, "eof");
    return val_symbol((uint32_t)idx);
}

static Val net_listen(VM *vm, Proc *p, Val *args, int nargs) {
    int port = (int)val_get_int(args[0]);

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        p->last_errno = errno;
        return val_int(-1);
    }

    int optval = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &optval, sizeof(optval));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(fd, 512) < 0) {
        p->last_errno = errno;
        close(fd);
        return val_int(-1);
    }

    set_nonblocking(fd);
    return val_int(fd);
}

/* net_listen_unix(path) -> fd | error symbol
 *
 * 与原版 Go UnixSocket 同形制：清理 stale socket、bind、listen，最后 chmod
 * 0600。差别是这里不盲删活 socket：先 connect 探测，连得上（或 backlog 满）
 * 就报 'in_use；只有 ECONNREFUSED / ENOENT 才认定 stale 并 unlink。
 */
static Val net_listen_unix(VM *vm, Proc *p, Val *args, int nargs) {
    if (nargs < 1 || !val_is_string(args[0]))
        return val_int(-1);
    HeapString *hs = val_get_string(args[0]);
    struct sockaddr_un addr;
    if (net_unix_addr(&addr, hs->data) < 0)
        return net_unix_error(vm, p, errno);

    struct stat st;
    if (lstat(hs->data, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            p->last_errno = EEXIST;
            return net_sym(vm, "not_socket");
        }
        int probe = socket(AF_UNIX, SOCK_STREAM, 0);
        if (probe < 0)
            return net_unix_error(vm, p, errno);
        set_nonblocking(probe);
        int rc = connect(probe, (struct sockaddr *)&addr, sizeof(addr));
        int pe = errno;
        close(probe);
        if (rc == 0 || pe == EAGAIN || pe == EWOULDBLOCK || pe == EINPROGRESS) {
            p->last_errno = EADDRINUSE;
            return net_sym(vm, "in_use");
        }
        if (pe != ECONNREFUSED && pe != ENOENT)
            return net_unix_error(vm, p, pe);
        if (unlink(hs->data) < 0 && errno != ENOENT)
            return net_unix_error(vm, p, errno);
    } else if (errno != ENOENT) {
        return net_unix_error(vm, p, errno);
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return net_unix_error(vm, p, errno);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        int err = errno;
        close(fd);
        return net_unix_error(vm, p, err);
    }
    if (listen(fd, 512) < 0) {
        int err = errno;
        close(fd);
        unlink(hs->data);
        return net_unix_error(vm, p, err);
    }
    set_nonblocking(fd);
    /* umask 只影响 bind 创建时的默认位；chmod 把最终权限钉死在 0600。
     * 不改进程 umask——那是全局状态，且会波及其它 actor 的文件操作。 */
    if (chmod(hs->data, 0600) < 0) {
        int err = errno;
        close(fd);
        unlink(hs->data);
        return net_unix_error(vm, p, err);
    }
    return val_int(fd);
}

static Val net_accept(VM *vm, Proc *p, Val *args, int nargs) {

    int server_fd = (int)val_get_int(args[0]);

    int client_fd = accept(server_fd, NULL, NULL);
    if (client_fd < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            vm_watch_fd(vm, p, server_fd, POLLIN);
            vm_yield(vm, p);
            return val_nil();
        }
        p->last_errno = errno;
        return val_int(-1);
    }

    set_nonblocking(client_fd);
    return val_int(client_fd);
}

/* ============================================================
 * net_accept_after(fd, ms) — accept 的带 deadline 变体。
 * 与 read_timeout 同构：EAGAIN 挂 POLLIN 时设 p->wait_deadline_ms，
 * poller 到点唤醒后整条 call 重执行，重入时 accept_waits 表判定超时
 * 并返回 nil（与 net_accept 的「尚未就绪」同形，但这里是终态）。
 * ms<=0 退化为无 deadline 的 net_accept；listener 已关 (EBADF) 返回
 * 'eof，其余 syscall 错误返回 -1 并写 net.errno()。
 * ============================================================ */
static Val net_accept_after(VM *vm, Proc *p, Val *args, int nargs) {
    if (nargs < 2)
        return val_int(-1);
    int server_fd = (int)val_get_int(args[0]);
    int64_t timeout_ms = (int64_t)val_get_int(args[1]);
    if (timeout_ms < 0)
        timeout_ms = 0;
    if (timeout_ms == 0)
        return net_accept(vm, p, args, 1);

    NetState *ns = get_net_state(vm);
    if (!ns)
        return val_int(-1);

    /* 重入：摘除本 pid 的 entry；deadline 已过返回 nil。 */
    {
        pthread_mutex_lock(&ns->lock);
        NetAcceptWait **pp = &ns->accept_waits;
        int expired = 0;
        int found = 0;
        while (*pp) {
            NetAcceptWait *e = *pp;
            if (e->pid == p->pid) {
                found = 1;
                *pp = e->next;
                if (mono_now_ms() > e->deadline_ms)
                    expired = 1;
                free(e);
                break;
            }
            pp = &e->next;
        }
        pthread_mutex_unlock(&ns->lock);
        if (found) {
            atomic_store(&p->wait_deadline_ms, -1);
            if (expired)
                return val_nil();
        }
    }

    int client_fd = accept(server_fd, NULL, NULL);
    if (client_fd < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            NetAcceptWait *e = malloc(sizeof(NetAcceptWait));
            if (!e)
                return val_int(-1);
            e->pid = p->pid;
            e->fd = server_fd;
            e->deadline_ms = mono_now_ms() + timeout_ms;
            pthread_mutex_lock(&ns->lock);
            e->next = ns->accept_waits;
            ns->accept_waits = e;
            pthread_mutex_unlock(&ns->lock);
            vm_watch_fd(vm, p, server_fd, POLLIN);
            atomic_store(&p->wait_deadline_ms, e->deadline_ms);
            vm_wake_poller(vm);
            vm_yield(vm, p);
            return val_nil();
        }
        p->last_errno = errno;
        if (errno == EBADF)
            return sym_eof(vm);
        return val_int(-1);
    }

    set_nonblocking(client_fd);
    return val_int(client_fd);
}

static Val net_read(VM *vm, Proc *p, Val *args, int nargs) {
    int fd = (int)val_get_int(args[0]);
    int max_len = 4096;
    if (nargs >= 2)
        max_len = (int)val_get_int(args[1]);
    if (max_len <= 0)
        max_len = 4096;
    if (max_len > 65536)
        max_len = 65536;

    char *buf = malloc((size_t)max_len);
    if (!buf)
        return val_int(-1);
    ssize_t n = read(fd, buf, (size_t)max_len);
    if (n < 0) {
        free(buf);
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            vm_watch_fd(vm, p, fd, POLLIN);
            vm_yield(vm, p);
            return val_nil();
        }
        p->last_errno = errno;
        return val_int(-1);
    }
    if (n == 0) {
        free(buf);
        return sym_eof(vm);
    }

    Val result = val_string(p, buf, (int)n);
    free(buf);
    return result;
}

/* ============================================================
 * net_read_timeout(fd, n, ms) — net_read 带 deadline 的变体。
 * EAGAIN 挂起时设 p->wait_deadline_ms（VM 的 I/O poller 会在 deadline
 * 到点唤醒 actor，整条 call 指令重执行），重入时靠 read_waits 表
 * （pid 键）区分「fd 可读」与「deadline 到」。
 * ============================================================ */
static Val net_read_timeout(VM *vm, Proc *p, Val *args, int nargs) {
    if (nargs < 3)
        return val_int(-1);
    int fd = (int)val_get_int(args[0]);
    int max_len = 4096;
    if (val_is_int(args[1]))
        max_len = (int)val_get_int(args[1]);
    if (max_len <= 0)
        max_len = 4096;
    if (max_len > 65536)
        max_len = 65536;
    int64_t timeout_ms = (int64_t)val_get_int(args[2]);
    if (timeout_ms < 0)
        timeout_ms = 0;

    NetState *ns = get_net_state(vm);
    if (!ns)
        return val_int(-1);

    /* 重入：摘除本 pid 的 entry；deadline 已过返回 'timeout，
     * 否则解锁落到下方 read（fd 已就绪或虚假唤醒）。 */
    {
        pthread_mutex_lock(&ns->lock);
        NetReadWait **pp = &ns->read_waits;
        int expired = 0;
        int found = 0;
        while (*pp) {
            NetReadWait *e = *pp;
            if (e->pid == p->pid) {
                found = 1;
                *pp = e->next;
                if (mono_now_ms() > e->deadline_ms)
                    expired = 1;
                free(e);
                break;
            }
            pp = &e->next;
        }
        pthread_mutex_unlock(&ns->lock);
        if (found) {
            atomic_store(&p->wait_deadline_ms, -1);
            if (expired)
                return net_sym(vm, "timeout");
        }
    }

    char *buf = malloc((size_t)max_len);
    if (!buf)
        return val_int(-1);
    ssize_t n = read(fd, buf, (size_t)max_len);
    if (n < 0) {
        free(buf);
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            NetReadWait *e = malloc(sizeof(NetReadWait));
            if (!e)
                return val_int(-1);
            e->pid = p->pid;
            e->fd = fd;
            e->deadline_ms = mono_now_ms() + timeout_ms;
            pthread_mutex_lock(&ns->lock);
            e->next = ns->read_waits;
            ns->read_waits = e;
            pthread_mutex_unlock(&ns->lock);
            vm_watch_fd(vm, p, fd, POLLIN);
            atomic_store(&p->wait_deadline_ms, e->deadline_ms);
            vm_wake_poller(vm);
            vm_yield(vm, p);
            return val_nil();
        }
        p->last_errno = errno;
        return val_int(-1);
    }
    if (n == 0) {
        free(buf);
        return sym_eof(vm);
    }

    Val result = val_string(p, buf, (int)n);
    free(buf);
    return result;
}

static Val net_write(VM *vm, Proc *p, Val *args, int nargs) {
    int fd = (int)val_get_int(args[0]);
    if (!val_is_string(args[1]))
        return val_int(-1);

    HeapString *hs = val_get_string(args[1]);
    ssize_t n = write(fd, hs->data, (size_t)hs->len);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            vm_watch_fd(vm, p, fd, POLLOUT);
            vm_yield(vm, p);
            return val_nil();
        }
        p->last_errno = errno;
        return val_int(-1);
    }
    return val_int((int64_t)n);
}

/* ============================================================
 * net_write_timeout(fd, s, ms) — net_write 带 deadline 的变体。
 * 与 read_timeout 同构：EAGAIN 挂 POLLOUT 时登记 write_waits，
 * poller 到点唤醒后重入返回 'timeout；ms<=0 退化为无 deadline 的
 * net_write 行为（保持既有调用方语义）。
 * ============================================================ */
static Val net_write_timeout(VM *vm, Proc *p, Val *args, int nargs) {
    if (nargs < 3 || !val_is_string(args[1]))
        return val_int(-1);
    int fd = (int)val_get_int(args[0]);
    int64_t timeout_ms = (int64_t)val_get_int(args[2]);
    if (timeout_ms < 0)
        timeout_ms = 0;
    if (timeout_ms == 0)
        return net_write(vm, p, args, 2);

    NetState *ns = get_net_state(vm);
    if (!ns)
        return val_int(-1);

    /* 重入：摘除本 pid 的 entry；deadline 已过返回 'timeout。 */
    {
        pthread_mutex_lock(&ns->lock);
        NetWriteWait **pp = &ns->write_waits;
        int expired = 0;
        int found = 0;
        while (*pp) {
            NetWriteWait *e = *pp;
            if (e->pid == p->pid) {
                found = 1;
                *pp = e->next;
                if (mono_now_ms() > e->deadline_ms)
                    expired = 1;
                free(e);
                break;
            }
            pp = &e->next;
        }
        pthread_mutex_unlock(&ns->lock);
        if (found) {
            atomic_store(&p->wait_deadline_ms, -1);
            if (expired)
                return net_sym(vm, "timeout");
        }
    }

    HeapString *hs = val_get_string(args[1]);
    ssize_t n = write(fd, hs->data, (size_t)hs->len);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            NetWriteWait *e = malloc(sizeof(NetWriteWait));
            if (!e)
                return val_int(-1);
            e->pid = p->pid;
            e->fd = fd;
            e->deadline_ms = mono_now_ms() + timeout_ms;
            pthread_mutex_lock(&ns->lock);
            e->next = ns->write_waits;
            ns->write_waits = e;
            pthread_mutex_unlock(&ns->lock);
            vm_watch_fd(vm, p, fd, POLLOUT);
            atomic_store(&p->wait_deadline_ms, e->deadline_ms);
            vm_wake_poller(vm);
            vm_yield(vm, p);
            return val_nil();
        }
        p->last_errno = errno;
        return val_int(-1);
    }
    return val_int((int64_t)n);
}

TaFunc net_funcs[] = {{"listen", net_listen, 1},
                      {"listen_unix", net_listen_unix, 1},
                      {"connect_unix", net_connect_unix, 1},
                      {"connect_unix_timeout", net_connect_unix, 2},
                      {"accept", net_accept, 1},
                      {"accept_after", net_accept_after, 2},

                      /* 可选 timeout 拆成两个名字：`external fn` 无法表达可选
                       * 参数，一个变参名会让声明与调用点二者必有一个说谎
                       * （见 lib/net.ta 头注释）。两个名字共用同一实现，
                       * net_connect 自校验 nargs。 */
                      {"connect", net_connect, 2},
                      {"connect_timeout", net_connect, 3},
                      {"read", net_read, -1}, /* -1 = variable args */
                      {"read_timeout", net_read_timeout, 3},
                      {"write", net_write, 2},
                      {"write_timeout", net_write_timeout, 3},
                      {"close", net_close, 1},

                      {"errno", net_errno, 0},
                      {NULL, NULL, 0}};

/* Dynamic module entry: dlsym("vm_load_self") after dlopen (main.c
 * find_cfunc_autoload). Registers the net.* module so the 7 primitives
 * resolve by name — lib/tcp.ta's external_fn signatures and the bootstrap
 * typecheck promises both land here at runtime. */
void vm_load_self(VM *vm) {
    /* Ignore SIGPIPE process-wide: net.write/read on a reset connection must
     * return EPIPE to TA code, not kill the process (issue #323, originally
     * issue #183 in the old tavm host — the disposition was lost when that
     * entry was deleted). Set on the module's one-time load path, before any
     * net.* call can run; the disposition is process-wide and inherited by
     * every thread (workers and the net resolver included). This is the only
     * point that covers all writers: the resolver's wake pipe has no portable
     * per-call equivalent (MSG_NOSIGNAL is Linux-only, SO_NOSIGPIPE does not
     * apply to pipes). */
    signal(SIGPIPE, SIG_IGN);
    vm_register_module(vm, "net", net_funcs, 14);
}