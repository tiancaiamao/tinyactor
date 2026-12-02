/*
 * os.c — Process environment module for TinyActor VM
 *
 *   os.getenv(name) -> String | nil  (nil when unset or bad arg)
 *   os.args()       -> list of String (argv as seen by the VM: argv[0] is
 *                      the executed script path, remaining entries are the
 *                      args after it)
 *   os.exit(code)   -> never returns (terminates the whole VM process)
 *   os.hostname()   -> String | -1    (-1 = hard error, see below)
 *   os.raw_stdin_read(n)
 *                   -> String | 'eof | -1 | nil  (nil = suspended, retry)
 *   os.raw_stdin_isatty() -> Bool
 *
 * stdin read is always non-blocking: it sets O_NONBLOCK on fd 0 itself on
 * every call (the editor/parent may have handed us a blocking pipe), then
 * vm_watch_fd(POLLIN)+vm_yield on EAGAIN instead of blocking the VM thread.
 *
 * Status convention (docs/c-module.md signal vocabulary): -1 is the hard
 * error signal (syscall failure); lib/os.ta lifts it to Result/Option.
 * getenv reports "unset" as nil (absence is not a failure); the TA layer
 * lifts nil to Option.None.
 *
 * Lazy C dylib (lib/os.dylib): not statically registered in main.c. The
 * first `os.raw_*` reference triggers find_cfunc_autoload → dlopen →
 * vm_load_self. The raw_* primitives register as FLAT dotted names (no
 * vm_register_module("os") entry), so is_builtin_module("os") stays false
 * and `import os` remains a real import that loads lib/os.ta — see the
 * registration note below.
 */

#include "ta.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* argv accessor from src/api.c (set by main.c via vm_set_argv). */
extern void vm_get_argv(int *argc, char ***argv);

static Val os_getenv(VM *vm, Proc *p, Val *args, int nargs) {
    if (!val_is_string(args[0]))
        return val_nil(); /* absence, not failure */
    HeapString *hs = val_get_string(args[0]);
    const char *v = getenv(hs->data); /* hs->data is NUL-terminated */
    if (!v)
        return val_nil();
    return val_string(p, v, (int)strlen(v));
}

static Val os_args(VM *vm, Proc *p, Val *args, int nargs) {
    int argc = 0;
    char **argv = NULL;
    vm_get_argv(&argc, &argv);
    /* Build the list right-to-left so prepending yields argv order. */
    Val list = val_nil();
    for (int i = argc - 1; i >= 0; i--) {
        if (!argv[i])
            continue;
        list = val_pair(p, val_string(p, argv[i], (int)strlen(argv[i])), list);
    }
    return list;
}

static Val os_exit(VM *vm, Proc *p, Val *args, int nargs) {
    exit(val_is_int(args[0]) ? (int)val_get_int(args[0]) : 1);
    /* not reached */
    return val_nil();
}

static Val os_hostname(VM *vm, Proc *p, Val *args, int nargs) {
    char buf[256];
    if (gethostname(buf, sizeof(buf)) != 0)
        return val_int(-1);
    buf[sizeof(buf) - 1] = '\0'; /* gethostname may truncate unterminated */
    return val_string(p, buf, (int)strlen(buf));
}

/* stdin read: same signal vocabulary as net.read — data String, EOF 'eof,
 * hard error -1 (p->last_errno), not-ready nil (actor suspended on POLLIN).
 * fd 0 is often a BLOCKING pipe inherited from the parent (an editor or
 * aioncore spawning the agent), so read(0, ...) alone would freeze the VM's
 * only OS thread. Force O_NONBLOCK on every call rather than assuming the
 * caller set it: F_SETFL acts on the shared open-file description, which a
 * parent (or another module) may have changed since the previous read. */
static Val os_stdin_read(VM *vm, Proc *p, Val *args, int nargs) {
    int max_len = 4096;
    if (nargs >= 1) {
        if (!val_is_int(args[0]))
            return val_int(-1);
        max_len = (int)val_get_int(args[0]);
    }
    if (max_len <= 0)
        max_len = 4096;
    if (max_len > 65536)
        max_len = 65536;

    int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (flags < 0) {
        p->last_errno = errno;
        return val_int(-1);
    }
    if (!(flags & O_NONBLOCK) && fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK) < 0) {
        p->last_errno = errno;
        return val_int(-1);
    }

    char *buf = malloc((size_t)max_len);
    if (!buf)
        return val_int(-1);
    ssize_t n = read(STDIN_FILENO, buf, (size_t)max_len);
    if (n < 0) {
        int err = errno;
        free(buf);
        if (err == EAGAIN || err == EWOULDBLOCK || err == EINTR) {
            vm_watch_fd(vm, p, STDIN_FILENO, POLLIN);
            vm_yield(vm, p);
            return val_nil();
        }
        p->last_errno = err;
        return val_int(-1);
    }
    if (n == 0) {
        free(buf);
        int idx = vm_intern_symbol(vm, "eof"); /* net.read's EOF signal */
        return val_symbol((uint32_t)idx);
    }

    Val result = val_string(p, buf, (int)n);
    free(buf);
    return result;
}

static Val os_stdin_isatty(VM *vm, Proc *p, Val *args, int nargs) {
    (void)vm;
    (void)p;
    (void)args;
    (void)nargs;
    return isatty(STDIN_FILENO) ? val_true() : val_false();
}

TaFunc os_funcs[] = {{"raw_getenv", os_getenv, 1},
                     {"raw_args", os_args, 0},
                     {"raw_exit", os_exit, 1},
                     {"raw_hostname", os_hostname, 0},
                     {"raw_stdin_read", os_stdin_read, 1},
                     {"raw_stdin_isatty", os_stdin_isatty, 0},
                     {NULL, NULL, 0}};

/* Dynamic module entry: dlsym("vm_load_self") after dlopen (main.c
 * find_cfunc_autoload).
 *
 * Register the raw primitives under their full dotted names, but WITHOUT a
 * vm_register_module("os") entry: a module-registry entry would make
 * `import os` a compile-time no-op (is_builtin_module) and lib/os.ta — the
 * Option/Result lift layer that owns the public API — would never load.
 * The TA module os owns the public namespace (getenv/args/exit/hostname);
 * C owns only the os.raw_* primitives. (Same reasoning as buffer's lazy
 * dylib, see Makefile.) */
void vm_load_self(VM *vm) {
    for (int i = 0; os_funcs[i].name != NULL; i++) {
        char qualified[64];
        snprintf(qualified, sizeof(qualified), "os.%s", os_funcs[i].name);
        vm_register(vm, qualified, os_funcs[i].fn, os_funcs[i].nargs);
    }
}