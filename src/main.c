// main.c — 宿主入口：CLI、.tabc 装载（parse_unit/link_unit）、帧名钩子；
// 运行循环（vm_run/worker_loop）在 scheduler.c，解释器本体在 vm.c，三 TU
// 经“装载接缝”（vm.c 的 extern 块）与 run_proc 约定衔接。
//
// 目标是接回 TA：值表示、堆、GC、符号表、打印器、C 模块全部用 TA 本体
// （ta.h / ta_inline.h / src/*.c），lisp 这层新的只有 opcode 集和 dispatch
// 主循环（在 vm.c），.tabc 由 compile.ta 生成。此前自建的 arena / sym_names /
// print_val / g_natives 都是分叉，已删除——分叉越活越贵，接回去时全部作废。
//
// 栈：求值栈就是 TA 的 Proc 栈（p->sp 区间）。TA 的 GC 只扫
// p->sp 界定的区间（src/gc.c:161,196），私有 C 数组里的活值会被回收
// ——这是实测结论（见 gc_root_test.c / gc_proc_stack_test.c），不是推测。
// 因此本文件的 sp 与 p->sp 逐点同步：sp 是解释器视角的深度（向上长），
// p->sp = -sp。所有栈读写经 LSTK，所有 sp 变更经 SP_SET。
//
// 一栈模型（见 README.md）：帧 = 栈上连续 slot（fn、args、let 槽），
// 无 locals 数组、无返回栈；每函数 maxd 编译期算好。栈容量由 TA 的
// proc_push 自动增长兜底（栈堆相撞时扩 arena），不再有 stack_cap 检查。
//
// 用法: tavm [-q] [--profile[=base]] [--version] file.tabc [目标程序参数...]
#include "ta.h"
#include "ta_inline.h"

// 工具链烙印（issue #573）：Makefile 经 -DTA_TOOLCHAIN_VERSION 传入
// `git describe --always --tags --dirty`。非 Makefile 构建（如 wasm 的
// emcc 直编）没有烙印 → 退回 unknown，--version 仍如实打印。
#ifndef TA_TOOLCHAIN_VERSION
#define TA_TOOLCHAIN_VERSION "unknown"
#endif

#include <dlfcn.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---- 宿主：TA 运行时 ---- */
static VM *g_vm;

static _Noreturn void oom(void) {
    fprintf(stderr, "tavm: out of memory\n");
    exit(1);
}

/* 退出漏斗（#638，评审 A3/A5 修正）：fatal / os.exit 类 exit() 可能从
 * worker 线程发起，此时 vm_run 的收尾（join 全部线程，见 vm_threads_stop）
 * 还在主线程脚下没跑，进程退出检查会把 finished-unjoined 线程报成
 * thread leak。join 只在主线程一处（vm_threads_stop 不变量），漏斗里没人
 * join；分工如下：
 *  - 登记：凡进漏斗的池 worker（无论输赢）先把「我在漏斗里」（exiting_mask）
 *    和「我不再跑 proc」（workers_done_mask）报给 VM —— 主线程收尾靠前者
 *    跳过 join、靠后者知道「此后不会再有新的漏斗进入者」（见
 *    vm_threads_stop 注释）。
 *  - 赢家（atomic_exchange 赢得 vm->exiting）：唯一被放行继续
 *    自己 exit() 链的线程，最终 _exit 它自己的 code，退出码语义不变。
 *  - 输家：不继续自己的链（会跟赢家抢退出码），原地等赢家 _exit 带走
 *    进程 —— 这一步的 sched_yield 忙等是合法的：等的是别人结束进程。
 *  - 主线程例外：无论输赢都自己 vm_threads_stop —— 只有它能 join。输了
 *    还自己继续 exit() 链会吞掉 worker 赢家的退出码，而且它不等收尾的话
 *    threads_join_done 永不置位、worker 赢家在漏斗里等放行 → 双向互等
 *    （评审 A3；修复前这种场景是立即退出，属回归）。放行赢家后主线程
 *    原地等进程消失。
 * g_vm 在 wasm 重入的 run_reset 窗口为 NULL，与 on_signal 同款防空。 */
static void poller_join_at_exit(void) {
    VM *vm = g_vm;
    if (!vm)
        return;
    int on_main = pthread_equal(vm->main_tid, pthread_self());
    int slot = vm_current_worker_slot();
    if (!on_main && slot >= 0) {
        /* 先登记（exiting 位在前、done 位在后：收尾方看到 done 全量时，
         * 每个 done 之前的 exiting 位必然可见 —— 各线程内 seq_cst 按程序
         * 序进全序），再去争收尾权。非池线程（现实中只有池 worker 和主
         * 线程会跑 proc，这分支是防御）无位可登记，只能按输家等死。 */
        atomic_fetch_or(&vm->exiting_mask, 1ULL << slot);
        atomic_fetch_or(&vm->workers_done_mask, 1ULL << slot);
    }
    int winner = !atomic_exchange(&vm->exiting, 1);
    vm_request_stop(vm);
    if (on_main) {
        vm_threads_stop(vm);
        if (!winner)
            for (;;)
                sched_yield(); /* 等赢家 worker _exit 带走进程 */
    } else if (winner) {
        /* 主线程收尾放行后回到调用方的 exit() 链 → _exit(本线程 code)。 */
        while (!atomic_load(&vm->threads_join_done))
            sched_yield();
    } else {
        for (;;)
            sched_yield(); /* 输家不抢退出码；赢家 _exit 时进程消失 */
    }
}

/* ---- 加载：单个 .tabc 编译单元 ----
 *
 * 图像态（词流 / fn 表 / 常量表）归 VM 所有（vm->words 等，vm_free 释放），
 * 装载器经 g_vm 直接写入；下面的静态量是装载期 scratch，装载完只剩
 * fn_codelen / fn_nameidx（link_unit / install_frame_hooks 还要读）。 */
static long nwords, wcap;
static long nfns, nconsts;
static long *fn_codelen, *fn_nameidx;
static long g_const_pos; /* 常量节词流起点（build_consts 解析用） */
/* 字符串常量 payload 旁表（按常量下标并排；非字符串为 NULL）。g_vm->g_consts
 * 存的是 tagged Val，裸指针对 LSan 不可见，需要这张真实指针表把 payload
 * 挂在全局根上（见 build_consts）。 */
static HeapString **g_const_strs;

static void build_consts(void);

static void load_words(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f)
        fatal("cannot open file");
    long x;
    while (fscanf(f, "%ld", &x) == 1) {
        if (nwords == wcap) {
            wcap *= 2;
            g_vm->words = realloc(g_vm->words, (size_t)wcap * sizeof(long));
            if (!g_vm->words)
                oom();
        }
        g_vm->words[nwords++] = x;
    }
    fclose(f);
}

/* 常量编码：0 int val | 1 nil | 2 true | 3 false | 4 sym | 5 string len bytes */
static Val parse_const(long *pp) {
    long kind = g_vm->words[(*pp)++];
    switch (kind) {
    case 0:
        return val_int(g_vm->words[(*pp)++]);
    case 1:
        return val_nil();
    case 2:
        return val_true();
    case 3:
        return val_false();
    case 4: {
        /* 符号 intern 用 vm_intern_symbol：同名同 id，eq? 按位比较才成立，
         * 打印也交给 TA 的 print_val（走 vm->symbols）。 */
        long len = g_vm->words[(*pp)++];
        char *s = malloc((size_t)len + 1);
        if (!s)
            oom();
        for (long j = 0; j < len; j++)
            s[j] = (char)g_vm->words[(*pp)++];
        s[len] = 0;
        int id = vm_intern_symbol(g_vm, s);
        free(s);
        return val_symbol((uint32_t)id);
    }
    case 5: {
        /* #278：字符串常量 malloc 直建（不进 proc 堆 → 永不搬移）。
         * HeapString 布局与 val_string 完全一致；TA 字符串不可变
         * （str.* 全走读访问器），全局共享一份无写者风险。 */
        long len = g_vm->words[(*pp)++];
        HeapString *hs = (HeapString *)malloc(sizeof(HeapString) + (size_t)len + 1);
        if (!hs)
            oom();
        hs->hdr.type = HEAP_STRING;
        hs->hdr.flags = 0;
        hs->len = (int)len;
        for (long j = 0; j < len; j++)
            hs->data[j] = (char)g_vm->words[(*pp)++];
        hs->data[len] = '\0';
        return lbox(TAG_STRING, (uint64_t)(uintptr_t)hs);
    }
    case 6: {
        /* 浮点字面量：kind 6 = len + UTF-8 文本（与字符串同布局），加载期
         * 一次 strtod。bootstrap 语言无 float 值，'float form 的文本端到端
         * 流到这里（约定见 lib/bootstrap/bytecode.ta const_words 的 kind 6）。strtod 失败给 0.0
         * —— 文本由自家 tokenizer 产生，只会是合法数字字面量。 */
        long len = g_vm->words[(*pp)++];
        char *s = malloc((size_t)len + 1);
        if (!s)
            oom();
        for (long j = 0; j < len; j++)
            s[j] = (char)g_vm->words[(*pp)++];
        s[len] = 0;
        double d = strtod(s, NULL);
        free(s);
        return val_float(d);
    }
    default:
        fatal("bad const kind");
    }
}

static void parse_unit(const char *path) {
    load_words(path);
    if (nwords < 3)
        fatal("truncated file");
    long p = 0;
    long ver = g_vm->words[p++];
    if (ver != TA_BC_VERSION) {
        fprintf(stderr,
                "tavm: image version mismatch: expected %d, got %ld —— 旧布局 .tabc 与现行 "
                "continuation 协议不兼容，重新编译（make bootstrap）\n",
                TA_BC_VERSION, ver);
        exit(1);
    }
    nfns = g_vm->words[p++];
    nconsts = g_vm->words[p++];
    g_vm->nconsts = nconsts; /* vm_free 释放常量表 payload 用 */
    if (nfns < 1)
        fatal("no functions");

    g_vm->fn_entry = malloc((size_t)nfns * sizeof(long));
    g_vm->fn_args = malloc((size_t)nfns * sizeof(long));
    g_vm->fn_maxd = malloc((size_t)nfns * sizeof(long));
    fn_codelen = malloc((size_t)nfns * sizeof(long));
    fn_nameidx = malloc((size_t)nfns * sizeof(long));
    if (!g_vm->fn_entry || !g_vm->fn_args || !g_vm->fn_maxd || !fn_codelen || !fn_nameidx)
        oom();

    /* 函数节：5 词头（nameidx entry nargs maxd codelen）+ 代码 */
    for (long i = 0; i < nfns; i++) {
        fn_nameidx[i] = g_vm->words[p++]; /* 常量池符号下标；-1 = 匿名（entry/lambda） */
        g_vm->fn_entry[i] = g_vm->words[p++];
        g_vm->fn_args[i] = g_vm->words[p++];
        g_vm->fn_maxd[i] = g_vm->words[p++];
        fn_codelen[i] = g_vm->words[p++];
        p += fn_codelen[i];
    }

    g_const_pos = p;
    build_consts();
}

/* 常量节 → 全局表 g_vm->g_consts（一次，#278）。除 string 外的 kind 都是
 * 立即数：int/nil/bool/float 直接装箱，sym 走 vm_intern_symbol 进程级
 * intern —— 没有任何值挂在 proc 堆上，栈帧不再需要常量区。 */
static void build_consts(void) {
    if (nconsts <= 0)
        return;
    g_vm->g_consts = (Val *)malloc((size_t)nconsts * sizeof(Val));
    if (!g_vm->g_consts)
        oom();
    g_const_strs = (HeapString **)calloc((size_t)nconsts, sizeof(HeapString *));
    if (!g_const_strs)
        oom();
    long cp = g_const_pos;
    for (long k = 0; k < nconsts; k++) {
        Val v = parse_const(&cp);
        g_vm->g_consts[k] = v;
        /* tagged Val（高 16 位 tag）LSan 扫不出裸指针 payload —— 旁表用
         * 真实指针把字符串常量挂在全局根上，否则退出时被误报成泄漏
         * （Linux ASan 下 exit 42，任何带字符串常量的程序在 kernfuzz
         * 里都判 crash/dump-fail）。 */
        if (val_tag(v) == TAG_STRING)
            g_const_strs[k] = (HeapString *)(uintptr_t)lpayload(v);
    }
}

/* ---- 单单元链接：GLOBAL 操作数（常量池符号下标）→ 本文件 fn_id，
 * 非本文件的名字装载期按名解析成宿主 cfunc 下标存 -(cf+1)（带点名先
 * dlopen 自动加载），CALL 期直接按下标调用。这里判定"名字是不是本单元
 * 定义"：是 → fn_id，否 → find_cfunc_autoload。 */
static const signed char g_optlen[LOP_COUNT] = {
    [LOP_CONST] = 2,
    [LOP_LOAD] = 2,
    [LOP_STORE] = 2,
    [LOP_LOADF] = 2,
    [LOP_PUSH] = 1,
    [LOP_ADD] = 1,
    [LOP_SUB] = 1,
    [LOP_MUL] = 1,
    [LOP_DIV] = 1,
    [LOP_MOD] = 1,
    [LOP_LT] = 1,
    [LOP_LE] = 1,
    [LOP_GT] = 1,
    [LOP_GE] = 1,
    [LOP_EQ] = 1,
    [LOP_PAIRP] = 1,
    [LOP_SYMP] = 1,
    [LOP_CONS] = 1,
    [LOP_CAR] = 1,
    [LOP_CDR] = 1,
    [LOP_JIF] = 2,
    [LOP_JUMP] = 2,
    [LOP_CALL] = 2,
    [LOP_TCALL] = 2,
    [LOP_RET] = 1,
    [LOP_MAKE_CLOSURE] = 3,
    [LOP_GLOBAL] = 2,
    [LOP_RESERVE] = 2,
    [LOP_RESERVED_28] = 1,
    [LOP_LOADP] = 2,
    [LOP_CONSTP] = 2,
    [LOP_GLOBP] = 2,
    [LOP_JIF_LT] = 3,
    [LOP_JIF_LE] = 3,
    [LOP_JIF_GT] = 3,
    [LOP_JIF_GE] = 3,
    [LOP_JIF_EQ] = 3,
    /* 立即数形态：词宽同源指令 +1（JIF_* 多带一个立即数字），但替代的
     * 「CONST_I + 源指令」少一个词 */
    [LOP_CONST_I] = 2,
    [LOP_ADD_I] = 2,
    [LOP_SUB_I] = 2,
    [LOP_JIF_EQ_I] = 4,
    /* tuple：TUPLE 两字（opcode + 槽数 n），其余单字 */
    [LOP_TUPLEP] = 1,
    [LOP_TUPLE] = 2,
    [LOP_TUPLE_REF] = 1,
    [LOP_TUPLE_LEN] = 1};

/* 把 rel（形如 lib/<mod>.<ext>）解析成宿主可执行文件旁的同名路径写入 out。
 * 懒加载 dylib 与 tavm 同树发布、同 ABI 钉死（TA_ABI_VERSION），宿主旁就是
 * 模块的唯一来源——不做 CWD 相对查找，否则任意目录下的 lib/<mod>.<ext> 都能
 * 劫持装载（典型：在另一个同种仓库里运行，拿到它旧 ABI 的产物），vendor 钉死
 * 版本的意义就被架空了。失败返回 0。 */
static int host_module_path(char *out, size_t cap, const char *rel) {
    char exe[512];
#ifdef __APPLE__
    uint32_t size = (uint32_t)sizeof(exe);
    if (_NSGetExecutablePath(exe, &size) != 0)
        return 0;
#else
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0)
        return 0;
    exe[n] = '\0';
#endif
    char *slash = strrchr(exe, '/');
    if (!slash)
        return 0;
    *slash = '\0';
    int m = snprintf(out, cap, "%s/%s", exe, rel);
    return m > 0 && m < (int)cap;
}

/* ---- 装载期 cfunc 解析（link_unit 专用）：名字带点 → dlopen 宿主可执行
 * 文件旁的 lib/<mod>.<ext>（host_module_path，唯一查找位置）
 * → vm_load_self → 重试。名字属于**静态注册的宿主模块**（冻结前缀：num/vm/…）
 * 而成员名找不到时返回 -1，由 link_unit 调 fatal_unknown_cfunc 报「名字写错」;
 * 其余情况（懒加载模块）进不去文件 / 缺 vm_load_self / 加载了但没这个函数
 * 就地报专项诊断并 exit(1)——三种失败模式可区分，不退化成通用报错（issue #281）。
 *
 * 判据是冻结前缀，不是「注册表里有没有这个前缀」：懒加载 dylib 也会注册，
 * 后者会让同一个 miss 的报错随装载顺序变（--cov 插桩镜像自己先调 cov.hit，
 * 就把 cov 注册掉了，cov.nosuchop 会从 "provides no (lib/cov.dylib)" 降级成
 * 通用报错）。已加载过的懒加载模块再 dlopen 一次是幂等的（同一个 handle），
 * 而这条路只在报错时走到，不会热。 */
static int find_cfunc_autoload(VM *vm, const char *name) {
    int cf = vm_find_cfunc(vm, name);
    if (cf >= 0)
        return cf;
    const char *dot = strchr(name, '.');
    if (!dot)
        return -1;
    int mod_len = (int)(dot - name);
    /* 静态注册的宿主模块没有 lib/<mod>.<ext> 可加载，也不该按「缺库」报 */
    if (vm_host_module_registered(vm, name, mod_len))
        return -1;
#ifdef __APPLE__
    const char *ext = "dylib";
#else
    const char *ext = "so";
#endif
    char rel[256];
#ifdef TA_MOD_TAG
    int n = snprintf(rel, sizeof(rel), "lib/%.*s_%s.%s", mod_len, name, TA_MOD_TAG_STR(TA_MOD_TAG),
                     ext);
#else
    int n = snprintf(rel, sizeof(rel), "lib/%.*s.%s", mod_len, name, ext);
#endif
    if (n <= 0 || n >= (int)sizeof(rel))
        return -1;
    /* 模块只在宿主旁找（见 host_module_path）；连宿主路径都解析不出来时，
     * 报错退回 rel，至少把模块名和缺的库说清楚。 */
    char mod_path[512];
    if (!host_module_path(mod_path, sizeof(mod_path), rel))
        snprintf(mod_path, sizeof(mod_path), "%s", rel);
    (void)dlerror(); /* 清残留错误，让下面拿到的 dlerror() 只属于本次 dlopen */
    void *handle = dlopen(mod_path, RTLD_NOW | RTLD_GLOBAL);
    if (!handle) {
        const char *err = dlerror();
        fprintf(stderr, "tavm: cannot load C module '%.*s' from %s: %s\n", mod_len, name, mod_path,
                err ? err : "unknown dlopen error");
        fprintf(stderr, "tavm: build the module first (e.g. `make %s`) or check the module name\n",
                mod_path);
        exit(1);
    }
    void (*reg)(VM *) = (void (*)(VM *))dlsym(handle, "vm_load_self");
    if (!reg) {
        fprintf(stderr,
                "tavm: C module '%.*s': %s does not export vm_load_self — not a TinyActor "
                "module or built for the wrong ABI; rebuild it\n",
                mod_len, name, mod_path);
        exit(1);
    }
    /* ABI check (issue #264 E3): a module links ta.h directly and touches Val
       internals, so a dylib built before the Val layout / opcode set changed
       would scramble memory silently. Every module exports ta_abi_version()
       via ta.h; read it back and refuse anything that is not this VM's ABI. */
    int (*mod_abi)(void) = (int (*)(void))dlsym(handle, "ta_abi_version");
    if (mod_abi == NULL) {
        fprintf(stderr,
                "tavm: C module '%.*s' (%s) exports no ABI version — built against an ABI "
                "older than this VM's v%d; rebuild it against the current ta.h\n",
                mod_len, name, mod_path, TA_ABI_VERSION);
        exit(1);
    }
    int mod_ver = mod_abi();
    if (mod_ver != TA_ABI_VERSION) {
        fprintf(stderr,
                "tavm: C module '%.*s' (%s) ABI mismatch: module is v%d, this VM is v%d — "
                "rebuild the module\n",
                mod_len, name, mod_path, mod_ver, TA_ABI_VERSION);
        exit(1);
    }
    reg(vm);
    cf = vm_find_cfunc(vm, name);
    if (cf < 0) {
        fprintf(stderr,
                "tavm: C module '%.*s' (%s) provides no '%s' — stale module build or "
                "misspelled function name; rebuild it\n",
                mod_len, name, mod_path, name);
        exit(1);
    }
    return cf;
}

/* cfunc 解析不到（link 期没注册、dlopen 不到模块、符号名拼错）：显式报错，
 * 不静默压 nil。C 模块的成员表是可选的（不 import 就没有 .so）——编译期不拦
 * 调用头，但「名字在宿主里找不到任何实现」永远是错的程序：压 nil 会让错误以
 * 某个值错误的形式在很远的地方现形，而 nil 在 TA 里本身是「挂起/重试」的语义
 * （issue #203）。报出缺的符号名 + 查找的模块，让「库没装」与「名字写错」当场
 * 可区分。 */
static _Noreturn void fatal_unknown_cfunc(const char *name) {
    if (name == NULL)
        fatal("native call with a bad symbol index");
    const char *dot = strchr(name, '.');
    if (dot == NULL)
        fprintf(stderr,
                "tavm: unknown C function '%s' (bare name: not registered by the host VM)\n", name);
    else
        fprintf(stderr, "tavm: unknown C function '%s' (module '%.*s')\n", name, (int)(dot - name),
                name);
    exit(1);
}

static void link_unit(void) {
    long *fn_of_sym = malloc((size_t)(nconsts > 0 ? nconsts : 1) * sizeof(long));
    if (!fn_of_sym)
        oom();
    for (long s = 0; s < nconsts; s++)
        fn_of_sym[s] = -1;
    for (long i = 0; i < nfns; i++) {
        if (fn_nameidx[i] < 0)
            continue;
        if (fn_nameidx[i] >= nconsts || val_tag(g_vm->g_consts[fn_nameidx[i]]) != TAG_SYM)
            fatal("bad fn name const");
        long sid = fn_nameidx[i];
        if (fn_of_sym[sid] >= 0)
            fatal("duplicate global");
        fn_of_sym[sid] = i;
    }
    for (long i = 0; i < nfns; i++) {
        long p = g_vm->fn_entry[i];
        long end = p + fn_codelen[i];
        while (p < end) {
            int op = (int)g_vm->words[p];
            if (op < 0 || op >= LOP_COUNT || g_optlen[op] <= 0)
                fatal("bad opcode");
            if (op == LOP_GLOBAL || op == LOP_GLOBP) {
                long o = g_vm->words[p + 1];
                if (o < 0 || o >= nconsts || val_tag(g_vm->g_consts[o]) != TAG_SYM)
                    fatal("GLOBAL: not a symbol const");
                long fid = fn_of_sym[o];
                if (fid < 0) {
                    /* 非本单元定义：装载期一次按名解析成 cfunc 下标（带点名
                     * 先 dlopen 自动加载），存 -(cf+1)；CALL 期直接调用 */
                    long sid = (long)(int)val_get_symbol(g_vm->g_consts[o]);
                    const char *name =
                        (sid >= 0 && sid < g_vm->sym_count) ? g_vm->symbols[sid] : NULL;
                    int cf = name ? find_cfunc_autoload(g_vm, name) : -1;
                    if (cf < 0)
                        fatal_unknown_cfunc(name);
                    g_vm->words[p + 1] = -(long)cf - 1;
                } else {
                    g_vm->words[p + 1] = fid;
                }
            }
            p += g_optlen[op];
        }
    }
    free(fn_of_sym);
}

/* ---- 宿主侧运行态：quiet / 帧名钩子 ---- */
/* -q：只跑不打印 entry 的值。 */
static int quiet = 0;

/* ---- CRASH 帧名 / 栈行走（ta.h walk_stack 钩子）----
 *
 * 共享的 proc_die（scheduler.c）与 profiler 走 vm_walk_stack → 本钩子。
 * lisp 图的调用帧就在 p->mem 的栈区：每帧 fn@base, args, cont 三 TAG_INT
 * 槽（ret_pc, caller_base, caller_cbase @ base+nargs+1..+3，显式
 * continuation 协议，见 docs/backend.md）。叶帧 = 当前 pc/base
 * （PROC_DIE_ISOLATED 在 proc_die 前发布）；caller 帧沿 cont 回溯。
 * 返回 fid = 图内 fn 下标，与 vm->fn_names（install_frame_hooks 按
 * fn_nameidx 填充）对齐；名字解析走共享 vm_fn_name 默认实现，profiler
 * 同样受益。 */
static long lisp_fid_of_pc(long pc) {
    for (long i = 0; i < nfns; i++) {
        if (pc < g_vm->fn_entry[i])
            return -1; /* 表按 emit 序递增，pc 还没进任何 fn */
        if (i + 1 >= nfns || pc < g_vm->fn_entry[i + 1])
            return i;
    }
    return -1;
}

/* 栈槽读（walker 专用，LSTK 的 const 版）：slot i ↔ 顶部第 i+1 个 Val */
static const Val *walk_slot(const Proc *p, long i) {
    return (const Val *)((const char *)p->mem + p->mem_size - (i + 1) * (int)sizeof(Val));
}

static int lisp_walk_stack(const VM *vm, const Proc *p, int *out, int max_depth) {
    if (p->sp >= 0)
        return 0; /* 建帧前（proc_frame_init 之前）：无帧可走，报告只出 reason 行 */
    int depth = 0;
    long pc = p->pc;
    long base = p->base;
    long live = -(long)p->sp; /* 栈行走只读已发布现场（PROC_DIE_ISOLATED/TICK） */
    while (depth < max_depth) {
        long fid = lisp_fid_of_pc(pc);
        if (fid < 0)
            break;
        out[depth++] = (int)fid;
        if (base == 0)
            break; /* entry 帧：无 caller —— 顶层就崩的 proc 叶帧足够 */
        /* 调用者帧：cont 三槽在本帧尾（base+nargs+1..+3） */
        long nargs = g_vm->fn_args[fid];
        /* 上界：cont 槽不在已发布栈深内（现场被截断）。
         * 下界：这些 base 都是「已发布」的陈值（发布只发生在控制转移边界），
         * 幽灵槽里读出来的 base 可以是负数 —— 负 base 永远小于 live，上界查
         * 不出来，walk_slot 就会算到 mem + mem_size 之外（越界读）。 */
        if (base < 0 || base + nargs + 3 > live)
            break;
        pc = val_get_int(*walk_slot(p, base + nargs + 1));
        base = val_get_int(*walk_slot(p, base + nargs + 2));
    }
    return depth;
}

/* ---- 帧名：内部符号 → 可读名 ----
 *
 * driver.ta 的 qual_prefix 把第三方模块名 mangle 成 "<末段>~<fnv32>"，
 * 非 pub 成员写成 "<mod>$<name>"。哈希是编译期身份，火焰图里只是噪声：
 * 这里统一去掉 "~<digits>" 并把 "$" 渲染成 "."（"widget~2633$hidden"
 * → "widget.hidden"）。返回的串 malloc，由 vm_free 释放（见 fn_names）。
 */
static char *display_fn_name(const char *raw) {
    const char *skip_from = NULL, *skip_to = NULL;
    const char *tilde = strchr(raw, '~');
    if (tilde) {
        const char *d = tilde + 1;
        while (*d >= '0' && *d <= '9')
            d++;
        /* 只有紧跟成员分隔符（或串尾）才是 qual_prefix 的哈希；别的 "~"
         * 可能是用户符号的一部分，原样保留。 */
        if (d > tilde + 1 && (*d == '$' || *d == '.' || *d == '\0')) {
            skip_from = tilde;
            skip_to = d;
        }
    }
    char *out = malloc(strlen(raw) + 1);
    if (!out)
        oom();
    size_t j = 0;
    for (const char *c = raw; *c; c++) {
        if (c == skip_from) {
            c = skip_to - 1; /* for 循环的 ++c 跳到后缀 */
            continue;
        }
        out[j++] = *c == '$' ? '.' : *c;
    }
    out[j] = '\0';
    return out;
}

/* 匿名 fn（fn_nameidx = -1，lambda / entry）的父函数 = 哪个函数体里有
 * MAKE_CLOSURE 指向它。一次性扫全图建 parent[fid] 表：lambda 可以嵌在
 * lambda 里，逐 fn 回扫会漏掉「父帧本身也匿名」的情况。按 g_optlen 走
 * 指令流；操作数与长度不合法就停，不把坏字节码变成误命名。 */
static long *build_closure_parents(void) {
    long *parents = malloc((size_t)(nfns > 0 ? nfns : 1) * sizeof(long));
    if (!parents)
        oom();
    for (long i = 0; i < nfns; i++)
        parents[i] = -1;
    for (long i = 0; i < nfns; i++) {
        long pc = g_vm->fn_entry[i], end = pc + fn_codelen[i];
        while (pc < end) {
            int op = (int)g_vm->words[pc];
            if (op < 0 || op >= LOP_COUNT)
                break;
            signed char len = g_optlen[op];
            if (len <= 0 || pc + len > end)
                break;
            if (op == LOP_MAKE_CLOSURE) {
                long fid = g_vm->words[pc + 1];
                if (fid >= 0 && fid < nfns && parents[fid] < 0)
                    parents[fid] = i;
            }
            pc += len;
        }
    }
    return parents;
}

/* 用已命名的父帧给匿名子帧命名，返回本轮新命名的数量。多轮调用直到没有
 * 进展，才能覆盖「A 命名后才轮到 A 创建的 B」以及反向的 fid 次序。 */
static int name_lambdas_from_parents(long *parents) {
    int named = 0;
    for (long i = 0; i < nfns; i++) {
        if (g_vm->fn_names[i])
            continue;
        long p = parents[i];
        if (p < 0 || p >= nfns || !g_vm->fn_names[p])
            continue;
        int n = snprintf(NULL, 0, "%s>lambda#%ld", g_vm->fn_names[p], i);
        char *name = malloc((size_t)n + 1);
        if (!name)
            oom();
        snprintf(name, (size_t)n + 1, "%s>lambda#%ld", g_vm->fn_names[p], i);
        g_vm->fn_names[i] = name;
        named++;
    }
    return named;
}

/* 装载后接通帧名：vm->fn_names[图内 fid]。具名 fn 的名字是去掉 mangle
 * 哈希的可读名；匿名 fn 由 MAKE_CLOSURE 的创建点命名为 "父>lambda#<fid>"。
 * 嵌套 lambda 逐轮传播；没有创建点的匿名 fn（入口或编译器直接生成的
 * 函数体）退化为 "lambda#<fid>"，不再打印不透明的 "fn#<fid>"。walk_stack
 * 钩子同理。单图进程（tavm 只加载一个 .tabc），图内下标就是全局 fid。 */
static void install_frame_hooks(void) {
    g_vm->fn_names = calloc((size_t)(nfns > 0 ? nfns : 1), sizeof(char *));
    if (!g_vm->fn_names)
        oom();
    for (long i = 0; i < nfns; i++) {
        long ci = fn_nameidx[i];
        if (ci < 0 || ci >= nconsts)
            continue;
        Val v = g_vm->g_consts[ci];
        if (val_tag(v) != TAG_SYM)
            continue;
        long sid = val_get_symbol(v);
        if (sid < 0 || sid >= g_vm->sym_count)
            continue;
        g_vm->fn_names[i] = display_fn_name(g_vm->symbols[sid]);
    }
    long *parents = build_closure_parents();
    while (name_lambdas_from_parents(parents))
        ;
    /* fid 0 是入口块，没有创建点也没有有意义的名字；保留 NULL 让 profiler
     * 打 "fn#0"，避免把入口误报成 lambda。 */
    for (long i = 1; i < nfns; i++) {
        if (g_vm->fn_names[i])
            continue;
        int n = snprintf(NULL, 0, "lambda#%ld", i);
        char *name = malloc((size_t)n + 1);
        if (!name)
            oom();
        snprintf(name, (size_t)n + 1, "lambda#%ld", i);
        g_vm->fn_names[i] = name;
    }
    while (name_lambdas_from_parents(parents))
        ;
    free(parents);

    g_vm->fn_names_count = (int)nfns;
    g_vm->fn_names_cap = (int)nfns;
    /* self-time 排名（prof.c）按 [0, fn_count) 枚举 fid：lisp 的 fid 空间就是
     * 图内下标（单图进程），与 fn_names 同源。fn_table 不填（tavm 不用）。 */
    g_vm->fn_count = (int)nfns;
    g_vm->walk_stack = lisp_walk_stack;
}

/* ============================================================
 * 宿主初始化：VM + 裸名谓词 + 静态 C 模块注册
 * ============================================================ */

/* C 的 1/0 → TA 布尔值：六个谓词的公共收尾。 */
static Val truth(int yes) { return yes ? val_true() : val_false(); }

/* 语义对齐 ta_inline.h 的 val_is_*。 */
static Val cfunc_intp(VM *vm, Proc *p, Val *a, int n) { return truth(val_is_int(a[0])); }
static Val cfunc_stringp(VM *vm, Proc *p, Val *a, int n) { return truth(val_is_string(a[0])); }
static Val cfunc_bytesp(VM *vm, Proc *p, Val *a, int n) { return truth(val_is_bytes(a[0])); }
static Val cfunc_pidp(VM *vm, Proc *p, Val *a, int n) { return truth(val_is_pid(a[0])); }
static Val cfunc_floatp(VM *vm, Proc *p, Val *a, int n) { return truth(val_is_float(a[0])); }
/* bool?: TAG_TRUE / TAG_FALSE 两个立即数标签，没有 val_is_* 可用。 */
static Val cfunc_boolp(VM *vm, Proc *p, Val *a, int n) {
    uint64_t t = val_tag(a[0]);
    return truth(t == TAG_TRUE || t == TAG_FALSE);
}

/* 名字 ↔ 入口，循环注册时名字只有这一处。元数恒 1：compile.ta 的
 * bare_cfunc 白名单里这些谓词都是一元，漏注册就炸在装载期
 * （link_unit 的 fatal_unknown_cfunc）—— 这张表是该白名单的宿主侧契约。 */
static const struct {
    const char *name;
    TaCFunc fn;
} bare_preds[] = {
    {"int?", cfunc_intp}, {"string?", cfunc_stringp}, {"bytes?", cfunc_bytesp},
    {"pid?", cfunc_pidp}, {"float?", cfunc_floatp},   {"bool?", cfunc_boolp},
};

/* worker 池大小默认 = 机器在线核数（与 BEAM +S / Go / GHC / JVM 同口径）：
 * actor 语义不依赖 worker 数，消息顺序只由 actor 内串行保证，单 worker 只是
 * 调度器的一种采样；要确定性才显式 NWORKERS=1。NWORKERS 覆盖默认值（含
 * =1），空串/非数字/<=0 静默回落默认——沿用旧行为，env 是调优旋钮，不为它
 * 新开报错出口。wasm 没有线程也不调 sysconf，维持 1；两侧都在此 clamp 到
 * TA_MAX_WORKERS（VM 的 worker 句柄数组定长）。 */
static int clamp_nworkers(long n) {
    if (n < 1)
        return 1;
    return n > TA_MAX_WORKERS ? TA_MAX_WORKERS : (int)n;
}

static void host_nworkers(VM *vm) {
#ifdef __EMSCRIPTEN__
    vm->nworkers = 1;
#else
    vm->nworkers = clamp_nworkers(sysconf(_SC_NPROCESSORS_ONLN));
#endif
    const char *env = getenv("NWORKERS");
    if (!env || !*env)
        return;
    char *end;
    long n = strtol(env, &end, 10);
    if (!*end && n > 0)
        vm->nworkers = clamp_nworkers(n);
}

/* wasm 没有 dlopen：Playground 的编译器自己读源码、拼字符串、出错退出全靠
 * str / buffer / file / os，用户程序还会调 int / float 的跨界转换，所以
 * build-wasm.sh 把这些静态链接进 VM，在这里显式注册。表里的符号由那一遍编译的
 *   -Dvm_load_self=ta_wasm_<mod>_load_self
 * 改名造出（每个 lib/<mod>.c 都导出同名入口，静态链接会撞车）。加模块 =
 * 下面 TA_WASM_MODULES 加一个名字 + build-wasm.sh 的 WASM_C_MODULES 加一个
 * 目录名，两处名字必须一致（漏改是链接期 undefined symbol，不是静默失效）。
 * 原型与调用由同一张表生成：名字只写一遍，不会漂。原生构建走不到这里，
 * 模块照样按需 dlopen。 */
#ifdef __EMSCRIPTEN__
#define TA_WASM_MODULES(X) X(str) X(buffer) X(file) X(os) X(int) X(float)

#define TA_WASM_DECL(m) void ta_wasm_##m##_load_self(VM *vm);
TA_WASM_MODULES(TA_WASM_DECL)
#undef TA_WASM_DECL

static void host_wasm_static_modules(VM *vm) {
#define TA_WASM_CALL(m) ta_wasm_##m##_load_self(vm);
    TA_WASM_MODULES(TA_WASM_CALL)
#undef TA_WASM_CALL
}
#endif

/* VM 构造 + 静态注册（proc_new 不在这里：两个宿主的 entry 建法不同）。 */
static VM *host_vm_init(void) {
    /* 不在 ta.h 里的模块注册入口：file / os / sexp / int / float 等已全部
     * 下沉为 lazy dylib（首个 file.* / os.raw_* / int.* 引用时
     * find_cfunc_autoload 自动 dlopen），不在宿主静态注册。 */
    extern void vm_register_vm_module(VM * vm);
    extern void vm_register_trace_module(VM * vm);

    VM *vm = vm_new();
    if (!vm)
        fatal("vm_new failed");
    host_nworkers(vm);
    for (size_t i = 0; i < sizeof bare_preds / sizeof bare_preds[0]; i++)
        vm_register(vm, bare_preds[i].name, bare_preds[i].fn, 1);
    vm_register_vm_module(vm);
    vm_register_trace_module(vm);
    vm_register_actor_primitives(vm);
#ifdef __EMSCRIPTEN__
    host_wasm_static_modules(vm);
#endif
    /* Registry above is host-static from here on: vm.is_builtin_module
     * (import 解析) must keep answering "no source layer" for exactly these
     * names even after a lazy dylib (str/file/os/sexp/buffer) dlopens. */
    vm_seal_host_modules(vm);
    return vm;
}

static Proc *host_init(void) {
    g_vm = host_vm_init();
    Proc *entry = proc_new(g_vm);
    if (!entry)
        fatal("proc_new failed");
    /* entry = main 进程：main_pid 供 scheduler 的崩溃上报/退出码判定
     * （scheduler.c：entry 异常死亡置 main_crashed，tavm 退出码 1）。 */
    g_vm->main_pid = entry->pid;
    /* entry 起步用 idle 档 512B，按需翻倍+gc 爬梯，与 tavm spawn 出的
     * proc 同机制（常量区在栈上，堆侧无须预留）。曾预留 4MB：gc 每轮
     * calloc/free 整块 arena，string-churn 实测 144 轮 ×0.24ms ≈ 36ms
     * （同题 tavm 0.85ms）——按需增长反而更便宜。 */
    proc_ensure_heap(entry);
    return entry;
}

/* ---- 重入复位 ----
 *
 * native 一进程只跑一次 run，下面这些静态量天生就是初值；wasm Playground
 * 在同一模块实例里 callMain 先编译、再跑产物（反复点 Run 还会更多次），
 * 不归零就串台：load_words 是 append 语义（nwords 不清 → 新词流写飞），
 * fn 表 / 词流 / 上一轮 VM 全泄漏。恢复态不在这里清：它已随 Proc
 * 归并（新 entry = 新 Proc = calloc 归零），只随 vm_free 一起还。
 * 只在重入时有净效果，首跑各 free(NULL)。 */
static void run_reset(void) {
    free(fn_codelen);
    free(fn_nameidx);
    fn_codelen = NULL;
    fn_nameidx = NULL;
    /* 旁表只是 payload 的真实指针视图（LSan 根，847c994），不拥有内存：
     * 先拆视图、再拆源——源（vm->g_consts 及字符串 payload）在下面
     * vm_free 里释放，视图必须先于它。漏还则下一轮 build_consts 的
     * calloc 覆写静态指针，旧表在重入场景被 LSan 判漏。 */
    free(g_const_strs);
    g_const_strs = NULL;
    /* load_words 是 append 语义（nwords 不清 → 新词流写飞）；
     * 词流/fn 表/常量表本体随下面的 vm_free 一起还。 */
    nwords = 0;
    wcap = 0;
    nfns = 0;
    nconsts = 0;
    g_const_pos = 0;
    quiet = 0;
    /* 重入窗口（g_vm 已空/正被还）里到达的信号：旧代码因 g_vm NULL 直接
     * 丢弃；交接标志随窗口一并清零，保持同一语义（见 scheduler.c
     * g_signal_stop 注释）。此处无任何并发（线程已 join / 未起），清零安全。 */
    vm_signal_reset();
    if (g_vm) {
        /* 上一轮 main 收尾已 vm_threads_stop（wasm 降级模式线程根本没起），
         * 这里把整个 VM 还掉——不还则每重入漏一张 1M 槽进程表 + 符号表。
         * vm_free 不触碰任何「当前 proc」——proc 只活在 run_proc 的栈上。 */
        vm_free(g_vm);
        g_vm = NULL;
    }
}

/* ---- 信号：优雅停机 ----
 *
 * SIGINT/SIGTERM → 优雅停止：worker 退出、io poller 收场、宿主打印
 * exit_val（#358）。真正的停机决策在正常线程（scheduler.c：worker_loop /
 * io_poller_thread 看到 vm_signal_pending 后调 vm_request_stop）。
 *
 * handler 只做 async-signal-safe 的两件事：vm_signal_mark() 写一个 volatile
 * sig_atomic_t + vm_wake_poller() 里的 write()。为什么不是直接
 * atomic_store(&vm->stop, 1)：atomic 内建不保证 async-signal-safe——TSAN
 * 等插桩会为每次原子操作进运行时抢全局锁，实测（#624）SIGINT 打进本
 * handler 后 atomic_store 被 TSAN 插桩拦截去抢 SlotLock 且永不返回，进程
 * 烧满 CPU 挂死 50+ 分钟。handler 及其直调链都不插桩（no_sanitize("thread")，
 * 见 scheduler.c 的 g_signal_stop / vm_wake_poller 注释）；本 handler 内
 * 唯一的 atomic_store（下方 SIGUSR2 门铃）正因处在未插桩链上才成立——
 * 换个 handler 记住这条，别只抄形状。完整论证见 scheduler.c 的
 * g_signal_stop 注释。g_vm 在 wasm 重入（run_reset 置空）窗口里为 NULL，
 * 必须防空；窗口内到达的信号由 run_reset 清标志丢弃（同旧行为）。 */
__attribute__((no_sanitize("thread"))) static void on_signal(int sig) {
    VM *vm = g_vm;
    if (sig == SIGUSR2) {
        /* attach 门铃（#625 的 TA_PROF 门只管启动时武装；这个补「没设就
         * 启动了」的进程）：handler 只置原子标志，消费在 worker 正常上下文。 */
        if (vm)
            atomic_store(&vm->prof_dump_req, 1);
        return;
    }
    vm_signal_mark();
    if (vm)
        vm_wake_poller(vm);
}

int main(int argc, char **argv) {
    atexit(poller_join_at_exit); /* #638: 退出漏斗兜底 join（主线程身份在 vm_new 烙定） */
    run_reset(); /* 重入场景静态态归零（详见函数注释）；首跑是空操作 */
    const char *path = NULL;
    const char *prof_out = NULL;
    int no_stop_signals = 0;
    int argi = 1; /* 第一个非 flag 参数 = .tabc 路径，其后全是目标程序参数 */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-q") == 0) {
            quiet = 1;
            argi = i + 1;
        } else if (strcmp(argv[i], "--version") == 0) {
            /* 版本身份（issue #573）：烙印的 commit + ABI/BC。ABI/BC 是
             * 安装根配套的判定锚（dylib / .tabc 装载期各自校验），随 commit
             * 一起印出来，别的项目钉版时一眼可对。早退分支：不进 VM。 */
            printf("tavm %s (TA_ABI_VERSION %d, TA_BC_VERSION %d)\n", TA_TOOLCHAIN_VERSION,
                   TA_ABI_VERSION, TA_BC_VERSION);
            return 0;
        } else if (strncmp(argv[i], "--profile", 9) == 0) {
            /* tavm 同款 --profile[=base]：预算边界采样（每 1000 条指令），prof_finish 写
             * <base>.json（speedscope）+ <base>.folded（折叠栈）。 */
            const char *a = argv[i];
            if (a[9] == '=' && a[10] != '\0')
                prof_out = a + 10;
            else if (a[9] == '\0')
                prof_out = "profile";
            else {
                fprintf(stderr, "error: unknown option: %s\n", a);
                return 1;
            }
            argi = i + 1;
        } else if (strcmp(argv[i], "--no-stop-signals") == 0) {
            /* 冻结型测试（inspect stack-dead/proc-stuck）的契约：池子必须冻
             * 到被 SIGKILL 为止。任何送达的 SIGINT/SIGTERM 都会走优雅停机
             * （vm_signal_mark → vm_request_stop → 服务线程回 -32002），
             * 冻结当场失效 —— CI 上一次无主 signal 就这么打穿过用例。此旗
             * 下不装 INT/TERM handler，改为阻塞（pending 永不投递）：冻结
             * 不受外部信号干扰，SIGKILL 收尾不受影响。必须在起线程前执行
             * —— vm_run 尚未建池，此刻 sigprocmask 即全进程掩码，之后创建
             * 的 worker / poller / 服务线程一并继承。 */
            no_stop_signals = 1;
            argi = i + 1;
        } else if (argv[i][0] == '-') {
            /* 路径之前的 flag 位置：认不出就报错，别当成 image 路径去 open
             * （否则 `tavm --trace 5 x.tabc` 报 "cannot open file"，看不出
             * 是自己写错了 flag）。 */
            fprintf(stderr, "error: unknown option: %s\n", argv[i]);
            return 1;
        } else {
            path = argv[i];
            argi = i;
            break;
        }
    }
    if (!path) {
        fprintf(stderr,
                "usage: %s [-q] [--profile[=base]] [--no-stop-signals] prog.tabc [target-args...]\n"
                "  --no-stop-signals  block SIGINT/SIGTERM instead of installing the\n"
                "                     graceful-stop handlers (freeze-shape test fixtures;\n"
                "                     SIGKILL is the only way to stop such a run)\n"
                "  --profile[=base]  sampling profiler; writes <base>.json (speedscope) +\n"
                "                    <base>.folded (flamegraph.pl) at run end\n"
                "  TA_PROF=1         arms vm.prof_dump: a running image can dump live\n"
                "                    snapshots mid-run (same --profile requirement)\n"
                "  TA_PROF_REQ=dir   SIGUSR2 attach: first `kill -USR2 <pid>` arms the\n"
                "                    sampler (no --profile needed); each further USR2\n"
                "                    writes <dir>/prof-<n>.{json,folded} and reports\n"
                "                    the path on stderr. Off by default: USR2 is\n"
                "                    consumed as a no-op bell, never kills.\n",
                argv[0]);
        return 1;
    }
    Proc *entry = host_init();
    /* 优雅停机（#358）：进程级信号处置，在 VM 就绪后装配；wasm 重入会
     * 反复经过这里，signal() 幂等。SIGPIPE 的忽略在 lib/net.c 的 vm_load_self
     * （懒加载单次入口），不在这里——它不是宿主启动路径的职责（#323/#357）。
     * SIGUSR2 门铃无条件注册（#612 的教训：默认处置是杀进程，装了 handler
     * 没设 TA_PROF_REQ 时消费点是 no-op，进程不再被 USR2 意外杀死）。
     * --no-stop-signals：INT/TERM 优雅停机对冻结型用例是干扰而非特性，
     * 阻塞两者、不装 handler（见上方 flag 分支注释）。 */
    signal(SIGUSR2, on_signal);
    if (no_stop_signals) {
        sigset_t stop_sigs;
        sigemptyset(&stop_sigs);
        sigaddset(&stop_sigs, SIGINT);
        sigaddset(&stop_sigs, SIGTERM);
        sigprocmask(SIG_BLOCK, &stop_sigs, NULL);
    } else {
        signal(SIGINT, on_signal);
        signal(SIGTERM, on_signal);
    }
    extern void vm_set_argv(int argc, char **argv);
    /* Set argv for TA code: g_argv[0] = .tabc 路径，get_arg(0) = 第一个
     * 目标参数（与 main.c:119 的语义对齐）。 */
    vm_set_argv(argc - argi, argv + argi);
    wcap = 1 << 12;
    g_vm->words = malloc((size_t)wcap * sizeof(long));
    if (!g_vm->words)
        oom();
    parse_unit(path);
    link_unit();
    install_frame_hooks();
    if (prof_out) {
        prof_init(g_vm, prof_out);
        /* TA_PROF=1（与 --profile 同设）：武装 vm.prof_dump —— 长跑进程中途
         * 抓火焰图的门。attach 也会从 worker 置位，故用原子写（布尔语义）。 */
        const char *live = getenv("TA_PROF");
        atomic_store_explicit(&g_vm->prof_live_armed, (live && *live && strcmp(live, "0") != 0),
                              memory_order_relaxed);
    }
    vm_run(g_vm, entry);
    /* worker 线程发起的 exit（os.exit / fatal，#638）在退出漏斗里发布了
     * 停机、正等主线程收尾后 _exit(code)。主线程不得再碰 VM / 产生输出 /
     * 覆盖退出码 —— 原地等它带走进程（正常路径 vm_run 尾的 vm_threads_stop
     * 已点亮 threads_join_done，赢家 worker 随即 _exit；进程消亡前这一步
     * 是纯等待）。 */
    while (atomic_load(&g_vm->exiting))
        sched_yield();
    /* PR #104 诊断：TA_DUMP_INTERNS=<path> 时 dump 全局 intern 表（每行
     * "idx name"，按 intern 序，非可打印字符转 ?）；未设置 → 零影响。 */
    const char *dump_path = getenv("TA_DUMP_INTERNS");
    if (dump_path && *dump_path) {
        FILE *df = fopen(dump_path, "w");
        if (df) {
            for (int i = 0; i < g_vm->sym_count; i++) {
                fprintf(df, "%d ", i);
                const char *s = g_vm->symbols[i];
                if (!s) {
                    fprintf(df, "(null)");
                } else {
                    for (const unsigned char *c = (const unsigned char *)s; *c; c++)
                        fprintf(df, "%c", (*c >= 32 && *c < 127) ? *c : '?');
                }
                fprintf(df, "\n");
            }
            fclose(df);
        }
    }
    /* 收场钩子：内省服务线程要 join，不能放在 if (prof_out) 里（没带
     * --profile 也要停）；钩子自己幂等，vm_free 还会兜一次。 */
    if (g_vm->inspect_stop_hook)
        g_vm->inspect_stop_hook(g_vm);
    if (prof_out)
        prof_finish(g_vm);
    if (!quiet) {
        print_val(g_vm, g_vm->exit_val);
        printf("\n");
    }
    fflush(stdout);
    /* main 崩溃 → 非零退出（main_crashed 由 proc_die 路径置位）。先取值：
     * run_reset 把整个 VM 还掉（其中 vm_free 扫残余 proc 的活堆与邮箱
     * fragment——设计 docs/c-resource-design.md §6.4 的第四条释放路径），
     * g_vm 随之置空。CLI 正常退出不走 proc_die，这一步是「忘记 close 不
     * 泄漏」在最常见形态下的唯一兜底：process 资源的 dtor 是 kill+waitpid，
     * 漏扫就留下活的孤儿子进程（OS 只回收内存与 fd，不替你 kill）。 */
    int crashed = atomic_load(&g_vm->main_crashed);
    run_reset();
    return crashed ? 1 : 0;
}
