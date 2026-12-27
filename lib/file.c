/*
 * file.c — File I/O module for TinyActor VM
 *
 *   file.read(path)       -> String | nil   (whole file as string)
 *   file.write(path, data) -> Int           (1 ok, 0 error; overwrite)
 *   file.exists(path)      -> Int           (1 exists, 0 missing)
 *   file.mkdir_p(path)     -> Int           (1 ok, 0 error, -1 invalid arg;
 *                                            recursively create dirs)
 *   file.list_dir(path)    -> list of String | -1 (directory entries; "."
 *                                            and ".." skipped)
 *   file.remove(path)      -> Int           (1 ok, -1 error; file or empty dir)
 *   file.rename(old, new)  -> Int           (1 ok, -1 error)
 *   file.cwd()             -> String | -1   (current working directory)
 *   file.stat(path)        -> list [size, mtime] | -1 (bytes, epoch seconds)
 *   file.read_range(path, offset, length)
 *                          -> String | nil  (byte window; nil on error)
 *   file.raw_reader_open(path) -> Resource | -1 (opaque Reader handle)
 *   file.raw_reader_read_range(h, offset, length)
 *                          -> String | -1 | -2 (window on an open handle)
 *   file.raw_reader_close(h) -> 1 | -1 | -2     (deterministic release)
 *   file.append(path, data)     -> Int (1 ok, -1 error; O_APPEND + fsync)
 *   file.write_sync(path, data) -> Int (1 ok, -1 error; tmp + fsync + rename)
 *   file.lock(path)      -> Resource | -1 (flock LOCK_EX)
 *   file.try_lock(path)  -> Resource | -1 (error) | -2 (lock busy)
 *   file.unlock(h)              -> Int (1 ok, -1 released, -2 not owner)
 *                               (unlock + close; the lock dies with the fd)
 *
 * Status convention: file.write/file.mkdir_p keep their historical 1/0/-1
 * status. The newer filesystem functions follow the unified signal
 * vocabulary (docs/c-module.md): -1 is the single hard-error signal
 * (syscall errno or bad argument), lifted to Result by lib/fs.ta.
 * file.stat returns a fixed-shape 2-element list [size_int, mtime_int]
 * instead of a dict because dicts land in a later batch; positional
 * access (car / car(cdr)) keeps it allocation-cheap and unambiguous.
 *
 * Uses standard C stdio. HeapString data is NUL-terminated (see
 * val_string in val.c), so hs->data is safe to pass to fopen/access.
 *
 * Lazy C dylib (lib/file.dylib): not statically registered in main.c. The
 * first `file.*` reference triggers find_cfunc_autoload → dlopen →
 * vm_load_self → vm_register_module("file"), exactly like buffer/str.
 */

#define _DEFAULT_SOURCE /* expose POSIX strdup/mkdir/stat under -std=c99 */

#include "ta.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

/* write_all: 处理短写与 EINTR；append/write_sync 共用的落盘原语。 */
static int write_all(int fd, const char *data, int len) {
    int done = 0;
    while (done < len) {
        ssize_t n = write(fd, data + done, (size_t)(len - done));
        if (n > 0) {
            done += (int)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return 0;
        }
    }
    return 1;
}

static Val file_read(VM *vm, Proc *p, Val *args, int nargs) {

    if (!val_is_string(args[0]))
        return val_nil();
    HeapString *hs = val_get_string(args[0]);

    FILE *f = fopen(hs->data, "rb");
    if (!f)
        return val_nil();

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return val_nil();
    }
    long sz = ftell(f);
    if (sz < 0) {
        fclose(f);
        return val_nil();
    }
    rewind(f);

    char *buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return val_nil();
    }

    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);

    Val result = val_string(p, buf, (int)got);
    free(buf);
    return result;
}

/* read_range: read at most `length` bytes starting at byte `offset`. */
static Val file_read_range(VM *vm, Proc *p, Val *args, int nargs) {

    if (!val_is_string(args[0]) || !val_is_int(args[1]) || !val_is_int(args[2]))
        return val_nil();

    long long offset = val_get_int(args[1]);
    long long length = val_get_int(args[2]);
    if (offset < 0 || length < 0)
        return val_nil();

    HeapString *hs = val_get_string(args[0]);
    FILE *f = fopen(hs->data, "rb");
    if (!f)
        return val_nil();

    if (fseek(f, (long)offset, SEEK_SET) != 0) {
        fclose(f);
        return val_nil();
    }

    if (length > 1024 * 1024 * 1024LL) {
        fclose(f);
        return val_nil();
    }
    char *buf = malloc((size_t)length + 1);
    if (!buf) {
        fclose(f);
        return val_nil();
    }

    size_t got = fread(buf, 1, (size_t)length, f);
    fclose(f);

    Val result = val_string(p, buf, (int)got);
    free(buf);
    return result;
}

/* Owned-fd payload: the Reader handle and the file lock share it — both are
 * "one open fd, released deterministically" (unlock / close / GC / actor
 * death / VM teardown). No module table, no lock. The Reader advances the
 * fd's own position with lseek + read; each call seeks to the requested
 * byte offset explicitly. */
typedef struct {
    int fd;
} FdState;

static void fd_dtor(void *p) {
    FdState *s = (FdState *)p;
    if (s->fd >= 0)
        close(s->fd);
    free(s);
}

/* raw_reader_open(path) -> Resource | -1 (open failure). */
static Val file_raw_reader_open(VM *vm, Proc *p, Val *args, int nargs) {
    if (!val_is_string(args[0]))
        return val_int(-1);
    HeapString *hs = val_get_string(args[0]);
    int fd = open(hs->data, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return val_int(-1);
    FdState *s = (FdState *)malloc(sizeof(FdState));
    if (!s) {
        close(fd);
        return val_int(-1);
    }
    s->fd = fd;
    return ta_resource_new(p, s, fd_dtor);
}

/* raw_reader_read_range(h, offset, length) -> String | -1 | -2.
 * Half-open byte window [offset, offset+length); short read at EOF is
 * returned as a shorter string (same choice as the one-shot read_range).
 * -1 = released/invalid handle or bad args, -2 = not owner. */
static Val file_raw_reader_read_range(VM *vm, Proc *p, Val *args, int nargs) {
    HeapResource *r;
    int st = ta_resource_open(args[0], p, &r, -1);
    if (st < 0)
        return val_int(st);
    if (!val_is_int(args[1]) || !val_is_int(args[2]))
        return val_int(-1);
    int64_t offset = val_get_int(args[1]);
    int64_t length = val_get_int(args[2]);
    if (offset < 0 || length < 0 || length > INT_MAX - 1)
        return val_int(-1);

    FdState *s = (FdState *)r->res->ptr;
    if (lseek(s->fd, (off_t)offset, SEEK_SET) == (off_t)-1)
        return val_int(-1);

    char *buf = malloc((size_t)length + 1);
    if (!buf)
        return val_int(-1);
    size_t got = 0;
    while (got < (size_t)length) {
        ssize_t n = read(s->fd, buf + got, (size_t)length - got);
        if (n > 0)
            got += (size_t)n;
        else if (n < 0 && errno == EINTR)
            continue;
        else
            break; /* EOF (or hard read error): report the short read */
    }
    Val result = val_string(p, buf, (int)got);
    free(buf);
    return result;
}

/* raw_reader_close(h) -> 1 | -1 | -2. Release is deterministic; a second
 * close reports -1 (closed), not the buffer module's idempotent 1. */
static Val file_raw_reader_close(VM *vm, Proc *p, Val *args, int nargs) {
    HeapResource *r;
    int st = ta_resource_open(args[0], p, &r, -1);
    if (st < 0)
        return val_int(st);
    ta_resource_release(r);
    return val_int(1);
}

static Val file_write(VM *vm, Proc *p, Val *args, int nargs) {

    if (!val_is_string(args[0]) || !val_is_string(args[1]))
        return val_int(-1);

    HeapString *path = val_get_string(args[0]);
    HeapString *data = val_get_string(args[1]);

    FILE *f = fopen(path->data, "wb");
    if (!f)
        return val_int(-1);

    size_t n = fwrite(data->data, 1, (size_t)data->len, f);
    int ok = (fclose(f) == 0) && ((int)n == data->len);
    return val_int(ok ? 1 : 0);
}

static Val file_exists(VM *vm, Proc *p, Val *args, int nargs) {

    if (!val_is_string(args[0]))
        return val_int(0);
    HeapString *hs = val_get_string(args[0]);
    return val_int(access(hs->data, F_OK) == 0 ? 1 : 0);
}

/* make_dir(path): create a single directory component. Returns 1 when the
 * directory exists afterwards (freshly created or already present), 0 on
 * any real failure — including when the path already exists as a regular
 * file (EEXIST but not a directory). */
static int make_dir(const char *path) {
    if (mkdir(path, 0755) == 0)
        return 1;
    if (errno != EEXIST)
        return 0;
    struct stat st;
    if (stat(path, &st) != 0)
        return 0;
    return S_ISDIR(st.st_mode) ? 1 : 0;
}

static Val file_mkdir_p(VM *vm, Proc *p, Val *args, int nargs) {

    if (!val_is_string(args[0]))
        return val_int(-1);
    HeapString *hs = val_get_string(args[0]);
    if (hs->len == 0)
        return val_int(0);

    /* Duplicate the path so components can be split in place. */
    char *path = strdup(hs->data);
    if (!path)
        return val_int(0);

    int ok = 1;
    /* Create every intermediate directory along the way (mkdir -p style).
     * Skipping a leading '/' keeps absolute paths rooted correctly. */
    for (char *p = path + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (!make_dir(path)) {
                ok = 0;
                break;
            }
            *p = '/';
        }
    }
    /* Create the final component, tolerating trailing slashes. */
    if (ok) {
        char *end = path + strlen(path);
        while (end > path + 1 && end[-1] == '/')
            end--;
        *end = '\0';
        if (!make_dir(path))
            ok = 0;
    }

    free(path);
    return val_int(ok ? 1 : 0);
}

/* Directory entries as a TA list of strings; "." and ".." are skipped.
 * Entries arrive in readdir order (unsorted) — lib/fs.ta / list.sort own
 * ordering. -1 = hard error (invalid path or a failed directory scan). */
static Val file_list_dir(VM *vm, Proc *p, Val *args, int nargs) {
    if (!val_is_string(args[0]))
        return val_int(-1);
    HeapString *hs = val_get_string(args[0]);

    DIR *d = opendir(hs->data);
    if (!d)
        return val_int(-1);

    Val list = val_nil();
    int read_error;
    for (;;) {
        errno = 0;
        struct dirent *ent = readdir(d);
        if (!ent) {
            read_error = errno;
            break;
        }
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        list = val_pair(p, val_string(p, ent->d_name, (int)strlen(ent->d_name)), list);
    }
    closedir(d);
    return read_error ? val_int(-1) : list;
}

/* remove(2) deletes a file or an empty directory. 1 ok, -1 hard error. */
static Val file_remove(VM *vm, Proc *p, Val *args, int nargs) {

    if (!val_is_string(args[0]))
        return val_int(-1);
    HeapString *hs = val_get_string(args[0]);
    return val_int(remove(hs->data) == 0 ? 1 : -1);
}

static Val file_rename(VM *vm, Proc *p, Val *args, int nargs) {

    if (!val_is_string(args[0]) || !val_is_string(args[1]))
        return val_int(-1);
    HeapString *old = val_get_string(args[0]);
    HeapString *new = val_get_string(args[1]);
    return val_int(rename(old->data, new->data) == 0 ? 1 : -1);
}

static Val file_cwd(VM *vm, Proc *p, Val *args, int nargs) {

    char buf[4096];
    if (!getcwd(buf, sizeof(buf)))
        return val_int(-1);
    return val_string(p, buf, (int)strlen(buf));
}

/* stat(2) as [size_bytes, mtime_epoch_seconds] — the fixed-shape list
 * documented in the module header. -1 = hard error. */
static Val file_stat(VM *vm, Proc *p, Val *args, int nargs) {

    if (!val_is_string(args[0]))
        return val_int(-1);
    HeapString *hs = val_get_string(args[0]);
    struct stat st;
    if (stat(hs->data, &st) != 0)
        return val_int(-1);

    return val_pair(p, val_int((long)st.st_size),
                    val_pair(p, val_int((long)st.st_mtime), val_nil()));
}

/* append: O_APPEND 写入一行并 fsync；不读、不截断原文件。 */
static Val file_append(VM *vm, Proc *p, Val *args, int nargs) {
    if (!val_is_string(args[0]) || !val_is_string(args[1]))
        return val_int(-1);
    HeapString *path = val_get_string(args[0]);
    HeapString *data = val_get_string(args[1]);
    int fd = open(path->data, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0)
        return val_int(-1);
    int ok = write_all(fd, data->data, data->len) && fsync(fd) == 0;
    int closed = close(fd);
    return val_int(ok && closed == 0 ? 1 : -1);
}

/* write_sync: 写 <path>.tmp → fsync → rename(path)；ai6 首次落盘使用。
 * 调用方必须持有对应 .lock，固定 tmp 名不会与其他写者冲突。 */
static Val file_write_sync(VM *vm, Proc *p, Val *args, int nargs) {
    if (!val_is_string(args[0]) || !val_is_string(args[1]))
        return val_int(-1);
    HeapString *path = val_get_string(args[0]);
    HeapString *data = val_get_string(args[1]);
    size_t n = (size_t)path->len + 5; /* ".tmp" + NUL */
    char *tmp = malloc(n);
    if (!tmp)
        return val_int(-1);
    snprintf(tmp, n, "%s.tmp", path->data);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        free(tmp);
        return val_int(-1);
    }
    int ok = write_all(fd, data->data, data->len) && fsync(fd) == 0;
    int closed = close(fd);
    if (ok && closed == 0 && rename(tmp, path->data) == 0) {
        free(tmp);
        return val_int(1);
    }
    unlink(tmp);
    free(tmp);
    return val_int(-1);
}

/* lock_fd: 与原版 pkg/session/session.go 同语义——锁文件持久存在（0600），
 * 锁本身随 fd 关闭/进程退出释放；另一个写者阻塞（try_lock 则立即失败）。
 * fd 以 Resource 交付而非裸 int：裸 int 一次误传就能 close 任意 fd，
 * Resource 让 unlock 只可能作用于本模块开出的 fd。 */
static Val lock_fd(VM *vm, Proc *p, Val path, int nonblock) {
    if (!val_is_string(path))
        return val_int(-1);
    HeapString *hs = val_get_string(path);
    int fd = open(hs->data, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0)
        return val_int(-1);
    int op = LOCK_EX | (nonblock ? LOCK_NB : 0);
    if (flock(fd, op) != 0) {
        int err = errno;
        close(fd);
        return val_int(nonblock && (err == EWOULDBLOCK || err == EAGAIN) ? -2 : -1);
    }
    FdState *s = (FdState *)malloc(sizeof(FdState));
    if (!s) {
        close(fd);
        return val_int(-1);
    }
    s->fd = fd;
    return ta_resource_new(p, s, fd_dtor);
}

static Val file_lock(VM *vm, Proc *p, Val *args, int nargs) { return lock_fd(vm, p, args[0], 0); }

static Val file_try_lock(VM *vm, Proc *p, Val *args, int nargs) {
    return lock_fd(vm, p, args[0], 1);
}

/* unlock(h) -> 1 | -1 | -2：显式 LOCK_UN 后释放句柄（dtor 关 fd，
 * 锁随之消亡）。-1 = 已释放/非法句柄，-2 = 非属主（句柄被 send 走）。 */
static Val file_unlock(VM *vm, Proc *p, Val *args, int nargs) {
    HeapResource *r;
    int st = ta_resource_open(args[0], p, &r, -1);
    if (st < 0)
        return val_int(st);
    FdState *s = (FdState *)r->res->ptr;
    int ok = flock(s->fd, LOCK_UN) == 0;
    ta_resource_release(r);
    return val_int(ok ? 1 : -1);
}

TaFunc file_funcs[] = {{"read", file_read, 1},
                       {"write", file_write, 2},
                       {"exists", file_exists, 1},
                       {"mkdir_p", file_mkdir_p, 1},
                       {"list_dir", file_list_dir, 1},
                       {"remove", file_remove, 1},
                       {"rename", file_rename, 2},
                       {"cwd", file_cwd, 0},
                       {"stat", file_stat, 1},
                       {"read_range", file_read_range, 3},
                       {"append", file_append, 2},
                       {"write_sync", file_write_sync, 2},
                       {"lock", file_lock, 1},
                       {"try_lock", file_try_lock, 1},
                       {"unlock", file_unlock, 1},
                       {"raw_reader_open", file_raw_reader_open, 1},
                       {"raw_reader_read_range", file_raw_reader_read_range, 3},
                       {"raw_reader_close", file_raw_reader_close, 1},
                       {NULL, NULL, 0}};

/* Dynamic module entry: dlsym("vm_load_self") after dlopen (main.c
 * find_cfunc_autoload). Registers the file.* module so the 18 primitives
 * resolve by name — lib/file.ta's external decls and the bootstrap
 * typecheck promises both land here at runtime. */
void vm_load_self(VM *vm) { vm_register_module(vm, "file", file_funcs, 18); }