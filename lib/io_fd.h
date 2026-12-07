/* io_fd.h — stdlib 层共享的 fd Resource payload ABI（issue #530 Phase 1）
 *
 * 所有以 fd 为本体的标准库模块（本期 lib/io.c；Phase 2+ 的 file / net /
 * process / tls）共用同一种 payload 布局、同一个 magic、同一个 dtor 和同一
 * 组构造 / open / detach 语义——fd ownership 收敛到 io.Fd（lib/io.ta 的
 * `type Fd { Fd(Resource) }`）的路上，各模块不得再各写一套 fd payload。
 *
 * 放在标准库层（lib/），不进 ta.h / VM：VM 只保留通用 ta_resource_*，
 * fd 专属语义是库的事（docs/c-resource-design.md）。
 *
 * payload（堆外，单 owner；堆内每持有者一份 HeapResource header）：
 *
 *   magic            IO_FD_MAGIC —— 识别「这是一份 io_fd payload」。
 *                    拿别的 Resource 冒充 io.Fd 调 io.* 在这里被拦下
 *                    （与 not-a-resource 同码 -1，见 io_fd_open）。
 *   fd               本体的 OS fd；dtor 只做 close(fd)。detach（如 Phase 2+
 *                    的 dup / ownership move）先置 -1 再做后续动作，dtor 对
 *                    -1 是 no-op —— close 恰好一次的不变量只由它保证。
 *   wait_deadline_ms 在途 bounded 操作（read_after / write_after）的绝对
 *                    deadline（monotonic ms），0 = 无。transient 状态随
 *                    payload 走而不是模块级登记表：访问由 actor ownership
 *                    串行化（同一 fd 同时至多一个 owner actor 在跑），无锁。
 *
 * dtor 约束（docs/c-module.md §6.1）：只做 OS 清理（close），不分配 TA 值、
 * 不重入 VM、不触发 GC —— 四条释放路径（close / GC / actor death / VM
 * teardown）都合法。
 *
 * 不提供 borrow_fd / raw fd getter：io.Fd 产生后继续使用原裸 fd 是 UB
 * （lib/io.ta 头注释）。 */
#ifndef TA_IO_FD_H
#define TA_IO_FD_H

#include "ta.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

#define IO_FD_MAGIC 0x10FD10FDu

typedef struct IoFd {
    uint32_t magic;
    VM *vm; /* 所属 VM：dtor 经 vm_close_fd 关闭（close-vs-poll 死锁防御）；
             * vm_free 时 poller 已停，vm_close_fd 退化为直接 close */
    int fd;
    int64_t wait_deadline_ms;
} IoFd;

/* 构造：malloc payload（OOM 与其它堆构造子同款 abort）。fd 由调用方先过
 * ownership 边界规范化（io_fd_set_nonblocking），失败方负责自己的 errno。 */
static inline IoFd *io_fd_create(int fd, VM *vm) {
    IoFd *f = (IoFd *)malloc(sizeof(IoFd));
    if (!f)
        abort();
    f->magic = IO_FD_MAGIC;
    f->vm = vm;
    f->fd = fd;
    f->wait_deadline_ms = 0;
    return f;
}

/* ownership 边界的一次性规范化：接管 fd 时强制 O_NONBLOCK（继承来的阻塞
 * 管道/设备是 #530 的靶子；F_SETFL 作用于共享 open-file description，所以
 * 在接管点设一次并从此独占，而不是每次调用打补丁）。0 = 成功，-1 = fcntl
 * 失败（errno 保留给调用方回填 last_errno）。 */
static inline int io_fd_set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0)
        return -1;
    if (flags & O_NONBLOCK)
        return 0;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0 ? -1 : 0;
}

/* 唯一 dtor：close(fd)，fd = -1 后幂等。只做 OS 清理。 */
static inline void io_fd_dtor(void *payload) {
    IoFd *f = (IoFd *)payload;
    if (f->fd >= 0) {
        vm_close_fd(f->vm, f->fd);
        f->fd = -1;
    }
    f->magic = 0;
    free(f);
}

/* 每个模块入口的唯一前置：ta_resource_open（resolve + owner check + released
 * check，closed_code 语义同 buffer）+ magic check。返回 0 并写出 payload；
 * -1 = 已释放 / 不是 Resource / magic 不符（foreign payload），-2 = 非属主
 * （fd 随 send 移交后旧副本）。 */
static inline int io_fd_open(Val v, Proc *self, HeapResource **out_r, IoFd **out_f,
                             int closed_code) {
    int st = ta_resource_open(v, self, out_r, closed_code);
    if (st != 0)
        return st;
    IoFd *f = (IoFd *)(*out_r)->res->ptr;
    if (f->magic != IO_FD_MAGIC)
        return -1;
    *out_f = f;
    return 0;
}

#endif /* TA_IO_FD_H */