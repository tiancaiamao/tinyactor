/*
 * io.c — shared non-blocking fd I/O primitives (issue #530 Phase 1)
 *
 * Every primitive operates on an io.Fd Resource (payload ABI: lib/io_fd.h,
 * `type Fd { Fd(Resource) }` in lib/io.ta). The fd was made non-blocking
 * once, at the ownership boundary (io.from_fd / future module constructors),
 * so a read(2) here can never block the VM's only OS thread on an inherited
 * blocking pipe — EAGAIN suspends the actor instead:
 *
 *   EAGAIN/EWOULDBLOCK -> vm_watch_fd(POLLIN/POLLOUT) + vm_yield, nil return
 *                         (docs/c-module.md §4: nil = suspended, retry)
 *   EINTR              -> immediate retry around the syscall. EINTR is not a
 *                         would-block (the poller has no reason to care) and
 *                         not a failure of the fd; this splits the difference
 *                         between os.c (EINTR suspends) and net.c (EINTR is a
 *                         hard error) — neither boundary is crossed, no
 *                         signal leaks.
 *   0 on read          -> 'eof (the shared EOF signal)
 *   other failure      -> -1, errno on p->last_errno (io.errno() reads back);
 *                         a released / foreign handle also reports -1 with
 *                         EBADF, so the TA lift has one error arm for "closed"
 *   -2                 -> not the owner (fd moved away with a send)
 *
 * read_after / write_after bound the wait with a deadline. The absolute
 * deadline lives in the payload (IoFd.wait_deadline_ms, lib/io_fd.h) — not
 * in a module-level wait table: the ccall protocol re-executes the whole
 * call on resume, and the payload is touched only by the owning actor, so
 * the re-entry finds its own deadline without any global registry or lock
 * (net.c's pid-keyed tables are the shape this avoids). The deadline is
 * armed on the first EAGAIN and cleared on every terminal return; on the
 * deadline wake the call re-executes, re-reads, and only if the fd is STILL
 * not ready does it report 'timeout — data that raced the deadline wins.
 *
 * io.from_fd / io.close never yield; construction + release stay out of the
 * cfuncs that suspend (the Resource/yield split the ccall arena requires).
 *
 * Lazy C dylib (lib/io.dylib): dlopened on the first io.* reference and
 * registered by vm_load_self as the `io` module — buffer.c's pattern. The
 * raw primitives keep their io.raw_* dotted names; lib/io.ta (imported
 * explicitly) owns the public typed API.
 */

#include "io_fd.h"
#include "ta.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>

static Val io_sym(VM *vm, const char *name) {
    return val_symbol((uint32_t)vm_intern_symbol(vm, name));
}

/* n clamp, same convention as net.read: <=0 -> 4096, cap 65536. */
static int io_clamp_len(Val v) {
    int n = 4096;
    if (val_is_int(v))
        n = (int)val_get_int(v);
    if (n <= 0)
        n = 4096;
    if (n > 65536)
        n = 65536;
    return n;
}

/* Shared preamble for the four I/O primitives. Returns 0 with *f set, or
 * the negative signal (-1 with EBADF on last_errno for closed/foreign,
 * -2 not owner). */
static int io_begin(Proc *p, Val handle, IoFd **f) {
    HeapResource *r;
    int st = io_fd_open(handle, p, &r, f, -1);
    if (st != 0) {
        if (st == -1)
            p->last_errno = EBADF;
        return st;
    }
    return 0;
}

/* io.from_fd(fd): take over a raw fd (the ownership-boundary escape hatch:
 * inherited stdin, legacy C extensions). Normalizes to non-blocking HERE —
 * not per call — then wraps it in a Resource. Never yields. On failure the
 * fd is NOT consumed (the caller still owns it). */
static Val io_from_fd(VM *vm, Proc *p, Val *args, int nargs) {
    (void)vm;
    (void)nargs;
    if (!val_is_int(args[0])) {
        p->last_errno = EINVAL;
        return val_int(-1);
    }
    int fd = (int)val_get_int(args[0]);
    if (fd < 0) {
        p->last_errno = EBADF;
        return val_int(-1);
    }
    if (io_fd_set_nonblocking(fd) != 0) {
        p->last_errno = errno;
        return val_int(-1);
    }
    return ta_resource_new(p, io_fd_create(fd, vm), io_fd_dtor);
}

/* Deadline bookkeeping shared by the two *_after primitives. Called on the
 * first EAGAIN with the absolute budget deadline; arms it in the payload.
 * Returns 0 = wait registered (caller suspends), 1 = already expired
 * (caller reports 'timeout). */
static int io_deadline_arm(IoFd *f, int64_t ms) {
    if (f->wait_deadline_ms == 0)
        f->wait_deadline_ms = mono_now_ms() + (ms < 0 ? 0 : ms);
    if (ta_deadline_passed(f->wait_deadline_ms)) {
        f->wait_deadline_ms = 0;
        return 1;
    }
    return 0;
}

/* io.read(fd, n) / io.read_after(fd, n, ms) — one read(2) per re-entry.
 * Unbounded: EAGAIN suspends on POLLIN until data. Bounded: the first
 * suspension also sets p->wait_deadline_ms so the poller wakes the actor
 * at the deadline even if the fd never becomes ready. */
static Val io_read(VM *vm, Proc *p, Val *args, int nargs) {
    IoFd *f;
    int st = io_begin(p, args[0], &f);
    if (st != 0)
        return val_int(st);
    int bounded = nargs >= 3;
    int max_len = io_clamp_len(args[1]);

    /* Clear any stale deadline from a previous wait (fresh entry point,
     * lib/net.c convention): a bounded wait arms p->wait_deadline_ms; the
     * VM only inits it once per proc, so an unbounded read after a
     * timed-out read_after would otherwise register with an expired
     * deadline and spin worker+poller until data arrives. */
    atomic_store(&p->wait_deadline_ms, -1);

    char *buf = malloc((size_t)max_len);
    if (!buf) {
        p->last_errno = ENOMEM;
        return val_int(-1);
    }
    ssize_t n;
    do {
        n = read(f->fd, buf, (size_t)max_len);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        int err = errno;
        free(buf);
        if (err == EAGAIN || err == EWOULDBLOCK) {
            if (bounded) {
                if (io_deadline_arm(f, (int64_t)val_get_int(args[2])))
                    return io_sym(vm, "timeout");
                atomic_store(&p->wait_deadline_ms, f->wait_deadline_ms);
                vm_wake_poller(vm);
            }
            vm_watch_fd(vm, p, f->fd, POLLIN);
            vm_yield(vm, p);
            return val_nil();
        }
        p->last_errno = err;
        f->wait_deadline_ms = 0;
        return val_int(-1);
    }
    f->wait_deadline_ms = 0;
    if (n == 0) {
        free(buf);
        return io_sym(vm, "eof");
    }
    Val result = val_string(p, buf, (int)n);
    free(buf);
    return result;
}

/* io.write(fd, s) / io.write_after(fd, s, ms) — one write(2) per re-entry
 * (the write-all loop lives in lib/io.ta, the same split as net.write vs
 * tcp.ta's write_all). Unbounded: EAGAIN suspends on POLLOUT. Bounded:
 * 'timeout when the deadline fires with the fd still not writable; the
 * write-all loop in TA keeps the partial count, so no bytes are hidden or
 * pretended rolled back. ms < 0 means no budget at all (lib/io.ta's
 * write_loop routes the unbounded io.write through raw_write_after): wait
 * on POLLOUT like the 2-arg raw_write. */
static Val io_write(VM *vm, Proc *p, Val *args, int nargs) {
    IoFd *f;
    int st = io_begin(p, args[0], &f);
    if (st != 0)
        return val_int(st);
    int bounded = nargs >= 3;
    if (!val_is_string(args[1])) {
        p->last_errno = EINVAL;
        return val_int(-1);
    }
    HeapString *hs = val_get_string(args[1]);

    /* Clear any stale deadline from a previous wait (see io_read). */
    atomic_store(&p->wait_deadline_ms, -1);

    ssize_t n;
    do {
        n = write(f->fd, hs->data, (size_t)hs->len);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        int err = errno;
        if (err == EAGAIN || err == EWOULDBLOCK) {
            if (bounded && val_get_int(args[2]) >= 0) {
                if (io_deadline_arm(f, (int64_t)val_get_int(args[2])))
                    return io_sym(vm, "timeout");
                atomic_store(&p->wait_deadline_ms, f->wait_deadline_ms);
                vm_wake_poller(vm);
            }
            vm_watch_fd(vm, p, f->fd, POLLOUT);
            vm_yield(vm, p);
            return val_nil();
        }
        p->last_errno = err;
        f->wait_deadline_ms = 0;
        return val_int(-1);
    }
    f->wait_deadline_ms = 0;
    return val_int((int64_t)n);
}

/* io.close(fd): deterministic release. Idempotent — an already-released
 * handle returns 1 again (ta_resource_release clears the header's payload
 * pointer, so every alias sees the same released state); a stale copy
 * (sent away) returns -2 and can never close the receiver's fd. */
static Val io_close(VM *vm, Proc *p, Val *args, int nargs) {
    (void)vm;
    (void)nargs;
    HeapResource *r;
    /* closed_code = 1: an already-released fd is a successful close. */
    int st = ta_resource_open(args[0], p, &r, 1);
    if (st == 1)
        return val_int(1);
    if (st != 0) {
        if (st == -1)
            p->last_errno = EBADF;
        return val_int(st);
    }
    if (((IoFd *)r->res->ptr)->magic != IO_FD_MAGIC) {
        p->last_errno = EBADF;
        return val_int(-1);
    }
    ta_resource_release(r);
    return val_int(1);
}

static Val io_errno(VM *vm, Proc *p, Val *args, int nargs) {
    (void)vm;
    (void)args;
    (void)nargs;
    return val_int(p->last_errno);
}

static TaFunc io_funcs[] = {{"raw_from_fd", io_from_fd, 1},   {"raw_read", io_read, 2},
                            {"raw_read_after", io_read, 3},   {"raw_write", io_write, 2},
                            {"raw_write_after", io_write, 3}, {"raw_close", io_close, 1},
                            {"raw_errno", io_errno, 0},       {NULL, NULL, 0}};

/* Dynamic module entry: dlsym("vm_load_self") after dlopen (main.c
 * find_cfunc_autoload). Ignore SIGPIPE process-wide on the one-time load
 * path: io.write to a pipe whose reader is gone must surface as EPIPE
 * through io.errno(), not kill the VM (net.c does the same for sockets;
 * the disposition is process-wide and idempotent when both dylibs load). */
void vm_load_self(VM *vm) {
    signal(SIGPIPE, SIG_IGN);
    vm_register_module(vm, "io", io_funcs, 7);
}