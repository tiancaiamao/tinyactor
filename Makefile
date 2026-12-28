CC ?= cc
UNAME_S := $(shell uname -s)

# ============================================================
# Shared library for dynamic C module loading
# macOS uses .dylib, Linux uses .so
#
# Each module is built per sanitizer configuration
# (lib/demo.dylib / lib/demo_asan.dylib / lib/demo_tsan.dylib, ...), so a
# sanitizer build never overwrites — or leaves behind — the plain module
# that the VM dlopens at startup. (A TSAN-instrumented
# lib/demo.dylib used to abort the plain VM with "Interceptors are not
# working", failing every test.)
# ============================================================
ifeq ($(UNAME_S),Darwin)
HTTP_EXT = dylib
else
HTTP_EXT = so
endif

# ============================================================
# Sanitizer support
#   ASAN=1 make tavm  → build with AddressSanitizer
#   TSAN=1 make tavm  → build with ThreadSanitizer
# ============================================================
# Sanitizer / coverage flag SETS — defined unconditionally, not inside the
# ifdef blocks below: the per-variant module pattern rules (further down)
# build ANY variant under ANY ambient configuration, so the flag texts must
# exist in every configuration (#415 flag-mix).
ASAN_CFLAGS  := -fsanitize=address -fno-omit-frame-pointer -O1 -g -DTA_MOD_TAG=asan -DTA_STACK_GUARD=1
ASAN_LDFLAGS := -fsanitize=address
TSAN_CFLAGS  := -fsanitize=thread -fno-omit-frame-pointer -O1 -g -DTA_MOD_TAG=tsan -DTA_STACK_GUARD=1
TSAN_LDFLAGS := -fsanitize=thread
COV_CFLAGS   := -fprofile-instr-generate -fcoverage-mapping -fno-omit-frame-pointer -O1 -g -DTA_MOD_TAG=cov -DTA_STACK_GUARD=1
COV_LDFLAGS  := -fprofile-instr-generate
ifdef ASAN
  ifdef TSAN
    $(error ASAN=1 and TSAN=1 are mutually exclusive)
  endif
  override SAN := asan
  override SAN_CFLAGS  := $(ASAN_CFLAGS)
  override SAN_LDFLAGS := $(ASAN_LDFLAGS)
else ifdef TSAN
  override SAN := tsan
  override SAN_CFLAGS  := $(TSAN_CFLAGS)
  override SAN_LDFLAGS := $(TSAN_LDFLAGS)
endif

# Coverage mode (COV=1): build with clang line/instr coverage so the test
# suite can be measured with llvm-profdata + llvm-cov (see "coverage" target).
# Like the sanitizer builds, the instrumented binary is a separate
# tavm (obj_cov) that loads its own lib/demo_cov module and never
# touches the plain build's modules.
ifdef COV
  ifdef SAN
    $(error COV=1 is mutually exclusive with ASAN=1 / TSAN=1)
  endif
  override COV_TAG     := cov
  # Compile with the clang from the same LLVM install that provides
  # llvm-profdata/llvm-cov. Apple clang writes raw profile format v8 while
  # LLVM >= 17 tools expect v10, and raw profiles are NOT backward
  # readable — a mismatched pair dies with "raw profile version mismatch".
  # An explicit CC= on the command line still wins (plain assignment).
  LLVM_BIN := $(dir $(shell command -v llvm-profdata 2>/dev/null))
  ifneq ($(LLVM_BIN),)
    CC = $(LLVM_BIN)clang
  endif
endif

# The C dialects/warning set every compile in this file shares — one
# definition, four references (the three CFLAGS variants below and the module
# builds' MOD_BASEFLAGS).
#
# -Wno-unused-parameter is deliberate and shared by the VM and the modules:
# these signatures are fixed by the host ABI (a cfunc is (VM*, Val*, int), a
# module entry takes the whole argv), so an unused parameter is normal there,
# not a smell. It replaces 254 `(void)x;` lines that restated what the
# signature already said.
#
# scripts/build-wasm.sh keeps its own copy of this list (emcc is handed a bash
# array, not a make variable); the two are kept in sync by hand on purpose —
# see the note there.
WARN_FLAGS = -Wall -Wextra -Wno-unused-parameter -std=c99

# Module-variant base flags — the common part of every module's compile
# flags. The final flags per variant are pinned by the pattern-specific
# variables further down (a module dylib's flags follow its filename suffix,
# never the ambient configuration, #415); -D_DEFAULT_SOURCE is appended on
# non-Darwin where glibc hides POSIX declarations.
MOD_BASEFLAGS = $(WARN_FLAGS) -I.

ifdef COV
  OBJ_DIR  := obj_cov
  CFLAGS    = $(WARN_FLAGS) -I. $(COV_CFLAGS)
  LDLIBS    = $(COV_LDFLAGS)
else ifdef SAN
  OBJ_DIR  := obj_$(SAN)
  CFLAGS    = $(WARN_FLAGS) -I. $(SAN_CFLAGS)
  LDLIBS    = $(SAN_LDFLAGS)
else
  OBJ_DIR  := src
  CFLAGS    = $(WARN_FLAGS) -O2 -I.
  LDLIBS    =
endif

# Toolchain identity, stamped into the tavm binary (issue #573): printed by
# `tavm --version` / `tinyactor --version`. A new commit therefore triggers a
# full rebuild (~1 min) — expected; partial stamping was rejected in the issue.
TOOLCHAIN_VERSION := $(shell git describe --always --tags --dirty 2>/dev/null || echo unknown)
CFLAGS += -DTA_TOOLCHAIN_VERSION=\"$(TOOLCHAIN_VERSION)\"

# Shared module output — one per build config (plain / _asan / _tsan / _cov),
# so a sanitizer/coverage build never overwrites the module the plain VM loads.
# MOD_SUFFIX is the single source of truth for the loader's per-config module
# filename infix (main.c formats lib/<mod>$(MOD_SUFFIX).<ext> under TA_MOD_TAG).
# It is exported so the test harness names any stub modules it fabricates the
# same way without re-deriving the tag logic in shell.
MOD_SUFFIX := $(COV_TAG:%=_%)$(SAN:%=_%)
DEMO_LIB := lib/demo$(MOD_SUFFIX).$(HTTP_EXT)
MATH_LIB := lib/math$(MOD_SUFFIX).$(HTTP_EXT)
TIME_LIB := lib/time$(MOD_SUFFIX).$(HTTP_EXT)
BUFFER_LIB := lib/buffer$(MOD_SUFFIX).$(HTTP_EXT)
PROCESS_LIB := lib/process$(MOD_SUFFIX).$(HTTP_EXT)
SEXP_LIB := lib/sexp$(MOD_SUFFIX).$(HTTP_EXT)
ENCODING_LIB := lib/encoding$(MOD_SUFFIX).$(HTTP_EXT)
RANDOM_LIB := lib/random$(MOD_SUFFIX).$(HTTP_EXT)
STR_LIB := lib/str$(MOD_SUFFIX).$(HTTP_EXT)
TLS_LIB := lib/tls$(MOD_SUFFIX).$(HTTP_EXT)
SHA256_LIB := lib/sha256$(MOD_SUFFIX).$(HTTP_EXT)
FILE_LIB := lib/file$(MOD_SUFFIX).$(HTTP_EXT)
OS_LIB := lib/os$(MOD_SUFFIX).$(HTTP_EXT)
NET_LIB := lib/net$(MOD_SUFFIX).$(HTTP_EXT)
IO_LIB := lib/io$(MOD_SUFFIX).$(HTTP_EXT)
TIMER_LIB := lib/timer$(MOD_SUFFIX).$(HTTP_EXT)
INSPECT_LIB := lib/inspect$(MOD_SUFFIX).$(HTTP_EXT)
COV_LIB := lib/cov$(MOD_SUFFIX).$(HTTP_EXT)
INT_LIB := lib/int$(MOD_SUFFIX).$(HTTP_EXT)
FLOAT_LIB := lib/float$(MOD_SUFFIX).$(HTTP_EXT)
JSON_LIB := lib/json$(MOD_SUFFIX).$(HTTP_EXT)

# Export the per-config module infix to every recipe's environment so test
# harnesses that fabricate stub modules (test/run_crash_tests.sh) name them the
# way the loader looks them up — no tag logic re-derived in shell. HTTP_EXT is
# exported for the same reason (the flag-mix gate in run_module_tests.sh names
# per-variant module targets).
export MOD_SUFFIX
export HTTP_EXT

ifdef GC_DEBUG
  CFLAGS += -DGC_DEBUG=1
endif

# ============================================================
# OpenSSL for the tls and sha256 modules (stdlib-port-plan Phase 6 #1) —
# consumed by the TLS_MODS / SHA256_MODS rules ONLY. Both are lazy dylibs
# (Phase A5-a): OpenSSL is a link dependency of lib/tls*.<ext> and
# lib/sha256*.<ext> and never of the tavm binary, so a missing brew
# openssl@3 breaks those module builds, not the whole VM.
#   macOS: Homebrew openssl@3 (keg-only, not on the default include/lib
#          search path) — fall back to pkg-config openssl when brew (or
#          the formula) is absent.
#   Linux: system libssl-dev via pkg-config, or plain -lssl -lcrypto.
# Per sanitizer variant: the TLS_MODS recipe adds TLS_CFLAGS/TLS_LIBS on
# top of MOD_CFLAGS/MOD_LDLIBS, so each variant links OpenSSL itself.
# ============================================================
ifeq ($(UNAME_S),Darwin)
OPENSSL_PREFIX := $(shell brew --prefix openssl@3 2>/dev/null)
endif
ifneq ($(OPENSSL_PREFIX),)
OPENSSL_CFLAGS := -I$(OPENSSL_PREFIX)/include
OPENSSL_LIBS   := -L$(OPENSSL_PREFIX)/lib -lssl -lcrypto
else
OPENSSL_CFLAGS := $(shell pkg-config --cflags openssl 2>/dev/null)
OPENSSL_LIBS   := $(shell pkg-config --libs openssl 2>/dev/null)
ifeq ($(OPENSSL_LIBS),)
OPENSSL_LIBS := -lssl -lcrypto
endif
ifeq ($(shell pkg-config --exists openssl 2>/dev/null && echo y),)
$(warning TLS: no OpenSSL dev files found (brew openssl@3 / pkg-config \
openssl both missed). Linking plain -lssl -lcrypto and hoping they are \
on the default search path; if the link fails, install them first — \
Debian/Ubuntu: apt-get install libssl-dev pkg-config, Fedora: \
dnf install openssl-devel pkgconf-pkg-config)
endif
endif


# Linux needs -ldl for dlopen/dlsym; macOS has it in libSystem
ifneq ($(UNAME_S),Darwin)
LDLIBS += -ldl
LDLIBS += -lm
# glibc hides POSIX declarations under strict -std=c99 (__STRICT_ANSI__),
# e.g. gethostname in unistd.h — gcc's gnu defaults masked this until the
# clang-based COV build hit it on Ubuntu CI. The VM uses POSIX APIs
# throughout (net/file/os/tls), so request them explicitly. No-op on BSD.
CFLAGS += -D_DEFAULT_SOURCE
# Same request for the module builds: MOD_BASEFLAGS feeds the per-variant
# module patterns below（原先这里直接 `MOD_CFLAGS +=`，现在模块 flag 由目标
# 后缀的 pattern 变量决定，#415）——漏掉这条，lib/*.c 在 Ubuntu coverage
# job 上又退回 strict c99：lib/os.c 的 gethostname 正是这样第二次红的
# （第一次是 VM 里的 src/os.c，即上一条的由来）。
MOD_BASEFLAGS += -D_DEFAULT_SOURCE
endif
# Export symbols for dynamically loaded modules (needed on Linux for dlopen)
ifeq ($(UNAME_S),Linux)
RDYNAMIC = -Wl,--export-dynamic
else
# macOS: allow shared lib to have unresolved symbols resolved at load time
UNDEF_OK = -undefined dynamic_lookup
endif

# ============================================================
# Per-variant module flags: a module dylib's flags follow its TARGET
# filename suffix, never the ambient configuration (#415 flag-mix).
#
# $(DRIVER_DEPS)/$(TEST_DEPS) list all four variants of each driver module,
# so a plain `make test` builds lib/sexp_asan.dylib too — keyed on the
# ambient MOD_CFLAGS it came out FRESH but uninstrumented (0 undefined-asan
# symbols vs 11 under ASAN=1), and the subsequent ASAN=1 line skipped it by
# mtime: that round ran with no ASan coverage on the C modules at all. The
# symmetric hazard — an ASAN=1/TSAN=1 build writing instrumented dylibs
# under the plain name that a later plain VM dlopens ("Interceptors are not
# working") — is pinned away by the same mechanism.
#
# Mechanism: GNU make pattern-specific variables, which apply to explicit
# rules whose target matches the pattern. When several patterns match one
# target (lib/sexp_asan.dylib matches both lib/%.$(EXT) and lib/%_asan.$(EXT))
# the LAST definition wins — so the plain pattern is listed first and the
# suffixed variants after it. The values here replace the ambient
# MOD_CFLAGS/MOD_LDLIBS wholesale (no other consumer remains), so each
# carries its own -O and gets -D_DEFAULT_SOURCE through MOD_BASEFLAGS.
lib/%.$(HTTP_EXT): MOD_CFLAGS := $(MOD_BASEFLAGS) -O2
lib/%.$(HTTP_EXT): MOD_LDLIBS :=
lib/%_asan.$(HTTP_EXT): MOD_CFLAGS := $(MOD_BASEFLAGS) $(ASAN_CFLAGS)
lib/%_asan.$(HTTP_EXT): MOD_LDLIBS := $(ASAN_LDFLAGS)
lib/%_tsan.$(HTTP_EXT): MOD_CFLAGS := $(MOD_BASEFLAGS) $(TSAN_CFLAGS)
lib/%_tsan.$(HTTP_EXT): MOD_LDLIBS := $(TSAN_LDFLAGS)
# cov modules are deliberately NOT instrumented (a dlopen'd library pulls in
# its own profile runtime and its counters never flush into the main
# executable's merged profraw): plain flags + the cov tag, and now under
# every ambient configuration — previously only a COV=1 build got this.
lib/%_cov.$(HTTP_EXT): MOD_CFLAGS := $(MOD_BASEFLAGS) -O2 -DTA_MOD_TAG=cov
lib/%_cov.$(HTTP_EXT): MOD_LDLIBS :=

TR_DECODE := tools/trace_decode

SRC     = src/val.c src/vm.c src/builtin.c src/scheduler.c src/gc.c src/resource.c src/api.c src/prof.c src/trace.c src/main.c
OBJ     = $(SRC:src/%.c=$(OBJ_DIR)/%.o)

.PHONY: all clean test test-basic test-gc test-actor test-module test-compiler \
        test-bootstrap test-example test-cli test-gc-asan test-gc-tsan \
        test-asan test-tsan test-tsan-ci test-cov coverage test-1m-actor test-1m-inspect \
        test-gc-long \
        test-unit-gate test-kl-link test-kl-sem \
        test-inspect test-inspect-client \
        bootstrap benchmark benchmark-regression \
                benchmark-clean fmt fmt-version-check kernfuzz-fast \
        test-fmt-guard test-tour wasm install \
        kernfuzz-nightly kernfuzz-snapshot-check kernfuzz-minimize

# Default build ships the complete C-module set: a bare `make clean; make`
# must leave a runtime where scripts can actually call demo/math/time/
# buffer/process (the dylibs are lazy-loaded; a missing one makes the call
# silently push nil instead of erroring).
MOD_LIBS := $(DEMO_LIB) $(MATH_LIB) $(TIME_LIB) $(BUFFER_LIB) $(PROCESS_LIB) \
            $(SEXP_LIB) $(ENCODING_LIB) $(RANDOM_LIB) $(STR_LIB) $(TLS_LIB) \
            $(SHA256_LIB) $(FILE_LIB) $(OS_LIB) $(NET_LIB) $(IO_LIB) \
            $(TIMER_LIB) $(INSPECT_LIB) $(COV_LIB) $(INT_LIB) $(FLOAT_LIB) \
            $(JSON_LIB)
all: tavm $(MOD_LIBS)

# vendor/ 是生成物，tinyactor.deps 才是入 git 的那份（唯一真相）：
# import "<树名>:<路径>" 只解析到 <根>/vendor/<树名>/<路径>.ta，所以仓库根
# 必须随时有一条 `tinyactor .` 自指链接，外加模块解析测试用的两棵 example
# 树（fixtures 在 test/fixtures/ 下）。命令幂等：指对就不动目录 mtime。
.PHONY: vendor
vendor:
	@./tinyactor vendor

# ============================================================
# make install PREFIX=<dir> — 安装根（issue #573）
# ============================================================
#
# 分发单位是「安装根」，不是单个可执行文件：tinyactor 脚本按 SCRIPT_DIR 找
# tavm，dylib 按宿主可执行文件旁兜底查找（main.c host_module_path），编译
# 半程的种子是 lib/bootstrap.tabc——四者必须同树配套，单拷 tavm 没有意义。
# PREFIX 内保持与仓库一致的相对布局（纯拷贝，无路径改写），所以安装根可以直接
# `tinyactor init` 给下游项目当 vendor 树。PREFIX 未给时报用法，不默认写
# /usr/local；cp 覆盖语义即幂等。bootstrap.tabc 最后拷：种子必须比它编译自的
# lib/bootstrap/*.ta 新，否则 ensure_tavm_driver 会在安装根里触发自重建。
.PHONY: install
install: all
ifndef PREFIX
	$(error usage: make install PREFIX=<dir> — no default prefix; refusing to guess (/usr/local etc.))
endif
		mkdir -p $(PREFIX)/lib/bootstrap
	cp tavm tinyactor $(PREFIX)/
# dylibs 按 issue 的「lib/*.dylib|*.so」glob 拷：all: 集合之外、已在本树构建过
# 的 plain 模块（如 make test 顺手建的 lib/io.dylib）也一并带走；sanitizer /
# coverage 变体（MOD_SUFFIX 中缀）是同源的另一套构建配置，不进安装根。
	for f in lib/*.$(HTTP_EXT); do \
	  case $$f in *_asan.*|*_tsan.*|*_cov.*) ;; \
	    *) cp $$f $(PREFIX)/lib/ ;; \
	  esac; \
	done
	cp lib/*.ta $(PREFIX)/lib/
	cp lib/bootstrap/*.ta $(PREFIX)/lib/bootstrap/
	cp lib/bootstrap.tabc $(PREFIX)/lib/
	@echo "installed toolchain root: $(PREFIX)"

# tavm: the VM binary — loader + main in src/main.c，随 SRC 进
# $(OBJ)（D3：与运行时对象同一编译单元集合），链接 TA 运行时（values、
# heap、GC、scheduler、C modules）。
.PHONY: tavm
# 原子重链（-o tmp && mv）：tavm 是 .PHONY，`make fmt` 等任何嵌套 make 都会
# 触发重链。GNU ld 的 -o 会先在目标路径建 0644 文件、链接完才 chmod——窗口内
# 并行 make -j8 test 的测试进程 exec 它得到 "Permission denied" (exit 126)
# （PR #274 ubuntu 首跑：fmt-guard 嵌套 make fmt × 基本类测试并发踩中）。mktemp
# 先建后 rm 再给 cc：mktemp 文件是 0600，留着会让产物永久不可执行。
tavm: $(OBJ)
	@tmp=$$(mktemp tavm.XXXXXX) || exit 1; rm -f "$$tmp"; \
	$(CC) $(CFLAGS) $(RDYNAMIC) -o "$$tmp" $(OBJ) -lpthread $(LDLIBS) || { rm -f "$$tmp"; exit 1; }; \
	rm -rf "$$tmp.dSYM"; mv -f "$$tmp" $@

# tavm_asan：kernfuzz 运行半程（tools/kernfuzz/tafuzz_arm.ta）的 ASan
# 底座。独立输出名——test-asan 故意用 ASAN=1 make tavm 覆盖 plain 版，
# kernfuzz 不得搅动 ./tavm（一条分支一个问题，不顺手动它）。
# 仅 SAN=asan 配置下有此规则：裸 `make tavm_asan` 无规则报错响亮，
# 不会静默建出无插桩的赝品。
ifeq ($(SAN),asan)
tavm_asan: $(OBJ)
	$(CC) $(CFLAGS) $(RDYNAMIC) -o $@ $(OBJ) -lpthread $(LDLIBS)
endif

# ============================================================
# Driver 运行期前置 —— 单一事实来源（invariant）
#
# INVARIANT：任何会在 recipe 里执行 driver 编译半程的 make 目标——
#   `./tavm -q lib/bootstrap.tabc ...`（bootstrap /
#   .tabc file 目标）或 `./tinyactor run|build|fmt`
#   （test-* / kernfuzz-* / backend-gate / benchmark / fmt*）——
# prerequisite 必须带上 $(DRIVER_DEPS)：直接引用本变量（TEST_DEPS /
# backend-gate / bootstrap / kernfuzz-snapshot-check），
# 或传递依赖携带它的目标——.tabc 文件目标（其 prerequisite 含
# $(DRIVER_DEPS)，见下）——跑 driver 必有
# .tabc，这条传递依赖总是成立（test-asan / kernfuzz-fast / fmt /
# benchmark 等即此类）。新增这类目标时引用本变量或上述目标，不要再逐处
# 粘贴 tavm + $(SEXP_MODS)（人肉记得加已被证明不可靠）。
#
# 丢了它的代价以前不是响亮报错，而是静默劣化：driver 运行期按模块名 dlopen
# lib/sexp.$EXT（main.c find_cfunc_autoload；lib/sexp.c = S-expr reader，
# cfunc/源码解析用）。模块缺失时 driver 不报错，改走"无限分配"路径一路
# 吃到 actor arena 上限，报出来的是误导性的：
#   tavm: fatal: actor heap arena exhausted (stack outgrew the arena)
# 现在（cfunc 解析不到即 fatal，main.c find_cfunc_autoload）同一场景是两行
# 直接的诊断——
#   tavm: cannot load C module 'sexp' from lib/sexp.dylib: <dlerror>
#   tavm: build the module first (e.g. `make lib/sexp.dylib`) or check the module name
# ——报错只是让"忘了加依赖"一眼可见；依赖本身照样必须有，不是可以不修。
# 本地手 build 过就绿、fresh clone 才红——coverage-c 自 #275 起 83 语料
# 全红即此因（kernfuzz-snapshot-check 把 $(TARGET) 换成 tavm 时连带
# 丢了这条传递依赖）。
#
# 展开时机坑：GNU make 对显式规则的 prerequisite 是读取时立即展开的，
# 所以本块（SEXP_MODS / DRIVER_DEPS 定义）必须位于所有使用点之前——
# 原来 SEXP_MODS 定义在文件后半部，早于本块的 driver 重建目标把它
# 读成了空依赖，同样是无人察觉的静默丢失。
# str module — the compiler itself calls str.* at runtime (tokenizer /
# typecheck / compile are all built on it), so the str dylibs are a driver
# runtime prerequisite exactly like lib/sexp. Defined here (before
# DRIVER_DEPS reads it — same expansion-order note as SEXP_MODS) so every
# driver-running target builds them, not just the test suite.
STR_MODS = lib/str.$(HTTP_EXT) lib/str_asan.$(HTTP_EXT) lib/str_tsan.$(HTTP_EXT) lib/str_cov.$(HTTP_EXT)
SEXP_MODS = lib/sexp.$(HTTP_EXT) lib/sexp_asan.$(HTTP_EXT) lib/sexp_tsan.$(HTTP_EXT) lib/sexp_cov.$(HTTP_EXT)
# file / os modules — driver.runtime prerequisites for the same reason as str:
# the compiler (driver.ta/modsig.ta) imports file, and driver.ta calls
# os.exit, so the dylibs must exist before the first compile half runs.
# Same expansion-order note as STR_MODS/SEXP_MODS.
FILE_MODS = lib/file.$(HTTP_EXT) lib/file_asan.$(HTTP_EXT) lib/file_tsan.$(HTTP_EXT) lib/file_cov.$(HTTP_EXT)
OS_MODS = lib/os.$(HTTP_EXT) lib/os_asan.$(HTTP_EXT) lib/os_tsan.$(HTTP_EXT) lib/os_cov.$(HTTP_EXT)
# net 不进 DRIVER_DEPS：编译半程（driver.ta）无 net.* 引用；但必须进
# TEST_DEPS——测试程序运行期的首次 net.* 调用走懒加载，COV 等变体构建
# 只建 TEST_DEPS 闭包，缺了就是 CI 上 "cannot load C module 'net'"
NET_MODS = lib/net.$(HTTP_EXT) lib/net_asan.$(HTTP_EXT) lib/net_tsan.$(HTTP_EXT) lib/net_cov.$(HTTP_EXT)
# io 模块（issue #530 Phase 1）——同 net：编译半程（driver.ta）无 io.* 引用，
# 只进 TEST_DEPS；测试程序运行期的首次 io.* 调用走懒加载。
IO_MODS = lib/io.$(HTTP_EXT) lib/io_asan.$(HTTP_EXT) lib/io_tsan.$(HTTP_EXT) lib/io_cov.$(HTTP_EXT)
TIMER_MODS = lib/timer.$(HTTP_EXT) lib/timer_asan.$(HTTP_EXT) lib/timer_tsan.$(HTTP_EXT) lib/timer_cov.$(HTTP_EXT)
# inspect 不进 DRIVER_DEPS（编译半程无 inspect.* 引用），只进 TEST_DEPS 与
# `make all`——懒 dylib，运行期首次 inspect.* 引用才装载。
INSPECT_MODS = lib/inspect.$(HTTP_EXT) lib/inspect_asan.$(HTTP_EXT) lib/inspect_tsan.$(HTTP_EXT) lib/inspect_cov.$(HTTP_EXT)
COV_MODS = lib/cov.$(HTTP_EXT) lib/cov_asan.$(HTTP_EXT) lib/cov_tsan.$(HTTP_EXT) lib/cov_cov.$(HTTP_EXT)
# int / float — 数值塔的跨界转换（int.to_float / float.to_int）。编译器自己
# 不用它们，所以只进 TEST_DEPS；`make all` 也建，免得手跑脚本时缺库。
INT_MODS = lib/int.$(HTTP_EXT) lib/int_asan.$(HTTP_EXT) lib/int_tsan.$(HTTP_EXT) lib/int_cov.$(HTTP_EXT)
FLOAT_MODS = lib/float.$(HTTP_EXT) lib/float_asan.$(HTTP_EXT) lib/float_tsan.$(HTTP_EXT) lib/float_cov.$(HTTP_EXT)
# json module — DOM parser + canonical escape (lib/json.c, issue #672). The
# compiler never imports json, so TEST_DEPS + `make all` only, like int/float.
JSON_MODS = lib/json.$(HTTP_EXT) lib/json_asan.$(HTTP_EXT) lib/json_tsan.$(HTTP_EXT) lib/json_cov.$(HTTP_EXT)
# buffer module — the .tabc writer (lib/bootstrap/bytecode.ta) composes its
# text in a Buffer, so the dylib is a driver runtime prerequisite exactly
# like str/file/os. Defined here, before DRIVER_DEPS reads it (same
# expansion-order note as STR_MODS); only the rule lives further down.
BUFFER_MODS = lib/buffer.$(HTTP_EXT) lib/buffer_asan.$(HTTP_EXT) lib/buffer_tsan.$(HTTP_EXT) lib/buffer_cov.$(HTTP_EXT)
DRIVER_DEPS = tavm $(SEXP_MODS) $(STR_MODS) $(FILE_MODS) $(OS_MODS) $(BUFFER_MODS)

# 后端双轨 gate：静态门（编译半程必须走种子宿主，不得旧链直连）+ bridge
# （语义表正/负例）+ corpus（test/basic 全量对拍）。默认 VM 切换的
# 决策数据源；红了就不许切。
.PHONY: backend-gate
# $(DRIVER_DEPS)：run_bridge/run_corpus 走 tinyactor run（编译半程），
# 裸跑本目标（fresh clone）必须先有 lib/sexp——CI job 里前面的
# `make clean && make` 恰好建过，掩盖了缺失。
backend-gate: $(DRIVER_DEPS) vendor
	@if grep -nF '"$$TAVM" "$$driver"' tinyactor; then \
		echo "错误：run_tavm 编译半程仍是旧链直连（应走 -q 种子宿主）" >&2; exit 1; \
	fi
	@if grep -nF '"$$BOOTSTRAP" fmt' tinyactor; then \
		echo "错误：tinyactor fmt 仍宿主旧链（应走 -q 种子宿主）" >&2; exit 1; \
	fi
	@if grep -n "^import codegen" test/backend/*.ta; then echo "错误：backend 链源码不得 import codegen（step7a 已从 lower-ast 拔除，不得回退）"; exit 1; fi
	sh test/backend/check_no_codegen_closure.sh
	sh test/backend/run_bridge.sh
	bash test/backend/run_corpus.sh

HDRS = ta.h ta_inline.h lib/json_core.h

# issue #591: TOOLCHAIN_VERSION 只存在于 CFLAGS 字符串里，make 对它的变化无感知
# —— pull 新提交后旧的 .o（烙着旧 stamp）不会重编，只重链接，装出错标安装根。
# 哨兵文件记录上次 stamp：版本变化时 cmp 不同 → mv 更新其 mtime → OBJ 全量重编；
# 版本没变时 cmp 相同、哨兵 mtime 不动 → 不触发无谓重建。每个 OBJ_DIR 变体
# （plain / _asan / _tsan / _cov）各有自己的哨兵，互不串扰。
# 注意：规则必须放在默认目标 all: 之后，否则哨兵自己会变成 make 的默认目标。
STAMP := $(OBJ_DIR)/.ta-toolchain-version

$(STAMP): FORCE | $(OBJ_DIR)
	@printf '%s' '$(TOOLCHAIN_VERSION)' > $@.tmp; \
	  if cmp -s $@.tmp $@; then rm -f $@.tmp; else mv $@.tmp $@; fi

$(OBJ): $(STAMP)

FORCE:
.PHONY: FORCE

$(OBJ_DIR)/%.o: src/%.c $(HDRS) | $(OBJ_DIR)
	$(CC) $(CFLAGS) -c -o $@ $<

$(OBJ_DIR):
	mkdir -p $@

# E3: demo module — minimal C module template (docs/c-module.md).
# One output per build config (plain / _asan / _tsan / _cov), so a sanitizer
# or coverage build never overwrites the module the plain VM loads.
DEMO_MODS = lib/demo.$(HTTP_EXT) lib/demo_asan.$(HTTP_EXT) lib/demo_tsan.$(HTTP_EXT) lib/demo_cov.$(HTTP_EXT)
$(DEMO_MODS): lib/demo.c $(HDRS)
	$(CC) $(MOD_CFLAGS) -fPIC -shared $(UNDEF_OK) -o $@ $< $(MOD_LDLIBS)

# math / time modules (stdlib-port-plan Workstream A / C) — same lazy-dylib
# pattern as demo. -lm: libm symbols must resolve at dlopen(RTLD_NOW) even
# on Linux where the plain VM link does not export them transitively.
MATH_MODS = lib/math.$(HTTP_EXT) lib/math_asan.$(HTTP_EXT) lib/math_tsan.$(HTTP_EXT) lib/math_cov.$(HTTP_EXT)
$(MATH_MODS): lib/math.c $(HDRS)
	$(CC) $(MOD_CFLAGS) -fPIC -shared $(UNDEF_OK) -o $@ $< -lm $(MOD_LDLIBS)

TIME_MODS = lib/time.$(HTTP_EXT) lib/time_asan.$(HTTP_EXT) lib/time_tsan.$(HTTP_EXT) lib/time_cov.$(HTTP_EXT)
$(TIME_MODS): lib/time.c $(HDRS)
	$(CC) $(MOD_CFLAGS) -fPIC -shared $(UNDEF_OK) -o $@ $< $(MOD_LDLIBS)
# buffer module (stdlib-port-plan Workstream A) — lazy dylib like math/time;
# static registration would make `import buffer` a builtin no-op and
# lib/buffer.ta (the Buffer ADT + lift) would never load.
# Variable BUFFER_MODS is defined above (with DRIVER_DEPS); only the rule
# lives here with the other lazy-dylib module rules.
$(BUFFER_MODS): lib/buffer.c $(HDRS)
	$(CC) $(MOD_CFLAGS) -fPIC -shared $(UNDEF_OK) -o $@ $< $(MOD_LDLIBS)

# encoding module — lazy dylib like buffer; the raw_* primitives moved out of
# src/encoding.c. Statically registering them would make `import encoding` a
# builtin no-op and lib/encoding.ta (the Result lift) would never load.
ENCODING_MODS = lib/encoding.$(HTTP_EXT) lib/encoding_asan.$(HTTP_EXT) lib/encoding_tsan.$(HTTP_EXT) lib/encoding_cov.$(HTTP_EXT)
$(ENCODING_MODS): lib/encoding.c $(HDRS)
	$(CC) $(MOD_CFLAGS) -fPIC -shared $(UNDEF_OK) -o $@ $< $(MOD_LDLIBS)

# random module — lazy dylib like buffer/encoding; the raw_* primitives moved
# out of src/random.c. Statically registering them would make `import random`
# a builtin no-op and lib/random.ta (the Result/Option lift) would never load.
RANDOM_MODS = lib/random.$(HTTP_EXT) lib/random_asan.$(HTTP_EXT) lib/random_tsan.$(HTTP_EXT) lib/random_cov.$(HTTP_EXT)
$(RANDOM_MODS): lib/random.c $(HDRS)
	$(CC) $(MOD_CFLAGS) -fPIC -shared $(UNDEF_OK) -o $@ $< $(MOD_LDLIBS)

# str module — lazy dylib like encoding/random; the primitives moved out of
# src/str.c. Statically registering them would make `import str` a builtin
# no-op and lib/str.ta (the external-fn signature layer) would never load.
# Variable STR_MODS is defined above (with DRIVER_DEPS); only the rule lives
# here with the other lazy-dylib module rules.
$(STR_MODS): lib/str.c $(HDRS)
	$(CC) $(MOD_CFLAGS) -fPIC -shared $(UNDEF_OK) -o $@ $< $(MOD_LDLIBS)

# tls module — lazy dylib like str/encoding; the primitives moved out of
# src/tls.c (Phase A5-a). Statically registering them would make `import
# tls` a builtin no-op and lib/tls.ta (the facade) would never load.
# The ONLY module with an external link dependency: OpenSSL goes in this
# rule (TLS_CFLAGS/TLS_LIBS), so the tavm binary itself never links it.
TLS_MODS = lib/tls.$(HTTP_EXT) lib/tls_asan.$(HTTP_EXT) lib/tls_tsan.$(HTTP_EXT) lib/tls_cov.$(HTTP_EXT)
$(TLS_MODS): lib/tls.c $(HDRS)
	$(CC) $(MOD_CFLAGS) $(OPENSSL_CFLAGS) -fPIC -shared $(UNDEF_OK) -o $@ $< $(MOD_LDLIBS) $(OPENSSL_LIBS)

# sha256 module — lazy dylib like tls; OpenSSL does the digest, so this
# rule carries the same OpenSSL link dependency (the tavm binary itself
# never links it). The module uses OpenSSL's low-level SHA256_* API
# because it is the only one whose state is a plain struct — an EVP
# context is opaque and cannot be carried in a value (lib/sha256.c).
# That API is deprecated since OpenSSL 3.0, so the warning is off here.
SHA256_MODS = lib/sha256.$(HTTP_EXT) lib/sha256_asan.$(HTTP_EXT) lib/sha256_tsan.$(HTTP_EXT) lib/sha256_cov.$(HTTP_EXT)
$(SHA256_MODS): lib/sha256.c $(HDRS)
	$(CC) $(MOD_CFLAGS) $(OPENSSL_CFLAGS) -Wno-deprecated-declarations -fPIC -shared $(UNDEF_OK) -o $@ $< $(MOD_LDLIBS) $(OPENSSL_LIBS)

# file module — lazy dylib like str; the 9 primitives moved out of
# src/file.c. Statically registering them would make `import file` a
# builtin no-op and lib/file.ta (the external-fn signature layer for the
# 6 extended fs fns) would never load.
$(FILE_MODS): lib/file.c $(HDRS)
	$(CC) $(MOD_CFLAGS) -fPIC -shared $(UNDEF_OK) -o $@ $< $(MOD_LDLIBS)

# os module — lazy dylib like buffer; the 4 raw_* primitives moved out of
# src/os.c. They register FLAT (os.raw_* names, no vm_register_module entry)
# so is_builtin_module("os") stays false and `import os` remains a real
# import loading lib/os.ta (the Option/Result lift + pub fns incl. exit).
$(OS_MODS): lib/os.c $(HDRS)
	$(CC) $(MOD_CFLAGS) -fPIC -shared $(UNDEF_OK) -o $@ $< $(MOD_LDLIBS)

# net module — lazy dylib like file; the net.* cfuncs moved out of src/net.c
# (the last module-level .c in src/). Keeps the net.* names
# (vm_register_module("net") in vm_load_self): tcp.ta's external_fn
# signatures and the bootstrap typecheck promises both land there.
# `import net` 是 host-module no-op（api.c is_builtin_module 硬编码），
# 运行期首次 net.* 引用走懒加载。
$(NET_MODS): lib/net.c $(HDRS)
	$(CC) $(MOD_CFLAGS) -fPIC -shared $(UNDEF_OK) -o $@ $< $(MOD_LDLIBS)

# io module (issue #530 Phase 1) — lazy dylib like net; the shared fd
# Resource ABI lives in lib/io_fd.h (stdlib layer, not ta.h/VM); Phase 2
# migrating modules list it in their own rule the same way.
$(IO_MODS): lib/io.c lib/io_fd.h $(HDRS)
	$(CC) $(MOD_CFLAGS) -fPIC -shared $(UNDEF_OK) -o $@ $< $(MOD_LDLIBS)

# timer module — lazy dylib like net; the timer.* cfuncs + the poller hooks
# moved out of src/timer.c. vm_load_self registers timer.* AND installs
# VM.timer_deadline_hook/timer_fire_hook (the only core->module reverse
# edge: the io poller's deadline scan, NULL = timer unused).
$(TIMER_MODS): lib/timer.c $(HDRS)
	$(CC) $(MOD_CFLAGS) -fPIC -shared $(UNDEF_OK) -o $@ $< $(MOD_LDLIBS)

# inspect module — lazy dylib like net/timer; vm_load_self registers the
# inspect.* cfuncs AND installs VM.inspect_stop_hook on serve (the reverse edge
# main.c / vm_free call at shutdown to join the service thread).
# 版本串手工注入：MOD_CFLAGS 不带 TA_TOOLCHAIN_VERSION（只有 VM 的 CFLAGS
# 有），describe 的 version 字段要和 `tavm --version` 同源；$(STAMP) 依赖让
# 版本变化时四个变体一起重编。
$(INSPECT_MODS): lib/inspect.c $(HDRS) $(STAMP)
	$(CC) $(MOD_CFLAGS) -DTA_TOOLCHAIN_VERSION=\"$(TOOLCHAIN_VERSION)\" -fPIC -shared $(UNDEF_OK) -o $@ $< $(MOD_LDLIBS)

# inspect 的 C 层直证（walk_dirty_test / oom_report_test / alloc_prof_test /
# prof_dump_test）：「arena 里只有半个对象」「>8 KiB 的 'oom 报告」「跳档的字节
# 权重」「快照之后的锁窗口」在 TA 侧造不出来，只能在 C 层摆。它们直接
# 链 VM 的对象（main.o 除外），所以跟着当前树的对象目录与变体走：一条规则覆盖
# 四个变体（后缀即 $(MOD_SUFFIX)），脚本不再自己猜 obj_asan/obj_tsan 与
# -fsanitize 链接参数。产物放 build/（唯一早就在 .gitignore 里的输出目录）。
INSPECT_CTESTS := build/walk_dirty_test$(MOD_SUFFIX) build/oom_report_test$(MOD_SUFFIX) \
                  build/alloc_prof_test$(MOD_SUFFIX) build/prof_dump_test$(MOD_SUFFIX) \
                  build/scenarios_test$(MOD_SUFFIX) build/proc_meta_test$(MOD_SUFFIX) build/deadlock_report_test$(MOD_SUFFIX)
export TA_INSPECT_CTEST_DIR := $(CURDIR)/build
build/%_test$(MOD_SUFFIX): test/inspect/%_test.c $(OBJ) $(HDRS)
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $< $(filter-out $(OBJ_DIR)/main.o,$(OBJ)) -lpthread $(LDLIBS)

# int / float — 数值塔的跨界转换，各一个函数。原先合住 src/num.c 静态注册，
# 是「C 模块都在 lib/」唯一的例外；拆开之后布局只剩一条规则：一个模块名
# 一个 lib/<名字>.c（懒加载器按首段推 dylib 名，没有例外可写）。
$(INT_MODS): lib/int.c $(HDRS)
	$(CC) $(MOD_CFLAGS) -fPIC -shared $(UNDEF_OK) -o $@ $< $(MOD_LDLIBS)

# -lm：float.c 用 trunc / fmod（libm 符号）。跟 math 规则一样显式写上，不指望
# 平台把 libm 顺带导出（macOS 的 libSystem、新 glibc 都会，旧的就未必）。
$(FLOAT_MODS): lib/float.c $(HDRS)
	$(CC) $(MOD_CFLAGS) -fPIC -shared $(UNDEF_OK) -o $@ $< -lm $(MOD_LDLIBS)

# json module — DOM parser + canonical escape; json_core.h (the shared
# escape header, also compiled into prof.o / inspect) rides in $(HDRS).
$(JSON_MODS): lib/json.c $(HDRS)
	$(CC) $(MOD_CFLAGS) -fPIC -shared $(UNDEF_OK) -o $@ $< $(MOD_LDLIBS)

# cov module — lazy dylib like net, no reverse edge at all (the poller
# never touches it); cov_dump_env died with the move (no caller).
$(COV_MODS): lib/cov.c $(HDRS)
	$(CC) $(MOD_CFLAGS) -fPIC -shared $(UNDEF_OK) -o $@ $< $(MOD_LDLIBS)

# process module (stdlib-port-plan Workstream C) — lazy dylib like buffer; 
# static registration would make `import process` a builtin no-op and
# lib/process.ta (the Proc ADT + lift) would never load.
PROCESS_MODS = lib/process.$(HTTP_EXT) lib/process_asan.$(HTTP_EXT) lib/process_tsan.$(HTTP_EXT) lib/process_cov.$(HTTP_EXT)
$(PROCESS_MODS): lib/process.c lib/io_fd.h $(HDRS)
	$(CC) $(MOD_CFLAGS) -fPIC -shared $(UNDEF_OK) -o $@ $< $(MOD_LDLIBS)

# sexp module (tavm bridge, test/backend) — lazy dylib like process;
# static registration would make `import sexp` a builtin no-op and
# lib/sexp.ta (the external-fn signatures) would never load.
# 变量 SEXP_MODS 的定义已上移到"Driver 运行期前置"（单一事实来源）：
# 本规则的 prerequisite 读取时展开，必须晚于定义。
$(SEXP_MODS): lib/sexp.c $(HDRS)
	$(CC) $(MOD_CFLAGS) -fPIC -shared $(UNDEF_OK) -o $@ $< $(MOD_LDLIBS)

# .tabc file 目标（TEST_DEPS 消费，见上）：种子已入库（7c-1），recipe = 用
# 现有种子自重建（tavm 编 driver，跑在全闭包 typecheck 上 ~12s）。懒重建
# 放在 per-test 的 run_tavm 里不行：coverage-c（make -j4 + 插桩 VM ~2.5x）
# 下多个冷重建并发挤 2 核，全部超 180s 测试窗口被杀 → 每个测试重复冷重建
# 的死亡螺旋——套件开跑前由 TEST_DEPS 串行建一次（本规则）。
# 运行期需要 $(DRIVER_DEPS)（tavm + lib/sexp dlopen）：串行构建 TEST_DEPS
# 时若缺依赖，.tabc 排在前面会撞 "dlopen failed" → 劣化 abort 134（Error 134）。
# D10 合一：重建实现的唯一来源是 `bootstrap` 目标（固定名 + 空产物校验 +
# 末行明确判决）——原 mktemp 路径失败会把临时产物留在工作区，
# 已随目标合一一并消灭；本规则只在种子过期时调它一次。
#
# `| tavm`（order-only）而非普通 prerequisite：tavm 是 .PHONY（构建配置
# ASAN/COV 变了 mtime 看不出来，只能每次重链），普通依赖会把「每次 make 都
# 重链」传染成「每次 make 都重跑 10s 自举」——make fmt / make fmt-check /
# 每个 TEST_DEPS 都白付一次。自举确实要先有能跑的 VM，但**不需要它变新**，
# 正是 order-only 的语义：先建、不因它变新而重建本目标。种子真正过期只在
# .ta 源头变了 / 某条 C 模块重新编出来时，那些是真实文件，mtime 判定可靠。
# 种子的源闭包：driver + 它 import 的 lib/bootstrap/*.ta 单元（自举那趟走全
# 闭包 typecheck，改任何一个单元都必须重出种子）。C 模块在 $(DRIVER_DEPS)
# 里（driver 运行时要 dlopen 它们），tavm 见下。
BOOTSTRAP_SRCS = $(wildcard lib/bootstrap/*.ta)

lib/bootstrap.tabc: $(BOOTSTRAP_SRCS) $(filter-out tavm,$(DRIVER_DEPS)) | tavm
	@$(MAKE) --no-print-directory bootstrap

# .kl 快照与种子是同一次 `make bootstrap` 的两个产物：它本地写出（不入 git），
# 供 G-C 测试与人工观察。谁过期都指向同一个 recipe，避免两条重建路径漂移。
lib/bootstrap/driver.kl: $(BOOTSTRAP_SRCS) $(filter-out tavm,$(DRIVER_DEPS)) | tavm
	@$(MAKE) --no-print-directory bootstrap

# inspect 客户端镜像：`tinyactor attach` 的执行体（tools/inspect_client.ta）。
# attach 是交互式路径，镜像交给 run_image 直跑（每次编译付 1-2s 不值当），
# 新鲜度检查与并发写在 tinyactor 的 ensure_inspect_client_image 里（同
# ensure_tavm_driver 范式）。产物被 .gitignore 的 *.tabc 覆盖（**不入库**），
# 本规则只让 `make` 提前建好 —— 测试的计时不必含一次编译。
# 依赖 := 编译半程要的驱动种子 + 编期 dlopen 的 C 模块（同 lib/bootstrap.tabc）。
# `| vendor tavm` 都是 order-only：两者都是 .PHONY（每次 make 都"变新"），放
# 普通 prerequisite 会把「每次 make 都重编」传染成每次白付 2s 编译；它们只是
# 得先存在（vendor/ 是 import 解析的根），不需要变新。
tools/inspect_client.tabc: tools/inspect_client.ta $(filter-out tavm,$(DRIVER_DEPS)) | vendor tavm
	./tinyactor build tools/inspect_client.ta tools/inspect_client.tabc

clean:
	rm -rf $(OBJ) obj_asan obj_tsan obj_cov coverage tavm tavm_asan \
		tavm_tsan lib/*.so lib/*.dylib lib/bootstrap/driver.kl

# ============================================================
# Benchmark targets
#   make benchmark            — run all runtime benchmarks
#   make benchmark-regression — run benchmarks and check for regression
#   make benchmark-compile    — compile-time bench (median-of-11)
#   make benchmark-vs-go      — TA vs Go: one service, four endpoints, the
#                                 client picks the load (DELAYC=0/4)
#   make benchmark-vs-go-fairness — TA vs Go: scheduler fairness
#   make benchmark-clean      — clean benchmark results
# ============================================================

# bootstrap 依赖：bench 首跑别在计时里做 driver 重建（16s 的重建
# 会灌进第一轮，把保存的 mean 拉成废数据；还会让 stderr 提示行混进 output）。
benchmark: tinyactor tavm bootstrap
	@bash benchmark/run_benchmarks.sh

benchmark-regression: tinyactor tavm bootstrap
	@bash benchmark/run_benchmarks.sh --regression

# benchmark-compile：编译时间基准（benchmark/compile/，issue #258）。
# 依赖 tinyactor/tavm/bootstrap 同 benchmark：被测对象要在计时之外先建好。
# MODE 透传给 run.sh：cold（默认）| warm | ratio，例如
#   make benchmark-compile MODE=ratio
benchmark-compile: tinyactor tavm bootstrap
	@bash benchmark/compile/run.sh $(MODE)

# benchmark-vs-go：TA vs Go 端到端对比（benchmark/vs-go/）——同一个服务、四个
# 端点：POST /light（64KB 摘要）、POST /heavy（16MB 摘要）、POST /delay1ms
# （睡 1ms）、POST /fairness（32 个 CPU-bound worker 跑 3s）。
# 负载是协议的一部分（大小固定），客户端决定负载形态：HEAVYPCT 是
# /heavy 的占比，DELAYC 是延迟敏感探针的条数。
# 内核是 OpenSSL 的 SHA-256：TA 侧走标准库模块 lib/sha256.ta，Go 侧走标准库
# 的 crypto/sha256；两边都钉在单 worker（NWORKERS=1 / GOMAXPROCS=1）。
# 需要 go 工具链。
#
#   make benchmark-vs-go                # 纯摘要 mix（DELAYC=0）
#   DELAYC=4 make benchmark-vs-go       # 加 4 条延迟敏感探针（sched case）
#   WORKERS=6 DELAYC=4 make benchmark-vs-go
benchmark-vs-go: tinyactor vendor
	@bash benchmark/vs-go/run.sh

# benchmark-vs-go-fairness：TA vs Go 的调度公平性（benchmark/vs-go/run-fairness.sh）——
# 同一个服务的 POST /fairness：32 个 CPU-bound worker 各自跑 3s，服务回传每个
# worker 的迭代次数，客户端算离散度（dev=(max-min)/max*100000）。
# TA 侧是 benchmark/vs-go/fairness.ta，Go 侧是同一协议的移植。
# 需要 go 工具链。
benchmark-vs-go-fairness: tinyactor vendor
	@bash benchmark/vs-go/run-fairness.sh

benchmark-clean:
	rm -rf benchmark/results/*.json benchmark/results/*.csv

# ============================================================
# Test targets
#   make test           — run all test categories
#   make test-basic     — language basics (fast, lightweight)
#   make test-gc        — GC correctness + benchmarks
#   make test-gc-asan   — GC tests with AddressSanitizer
#   make test-gc-tsan   — GC tests with ThreadSanitizer
#   make test-actor     — actor model / concurrency
#   make test-module    — module system
#   make test-compiler  — compiler/parser/typecheck
#   make test-bootstrap — self-hosting + fixed point
#   make test-example   — example scripts
# ============================================================

# $(DRIVER_DEPS) 在列：tinyactor run 默认走 tavm 路径，测试进程需要 tavm
# 二进制（CI 的 test/coverage/benchmark job 全在这里翻过车——本地手 build
# 过所以绿）；TEST_DEPS 不做 make all，缺 lib/sexp.so 时 driver 编译半程
# 的第一个 sexp.* 调用就 fatal（`cannot load C module 'sexp' from
# lib/sexp.so: <dlerror>`，见 main.c find_cfunc_autoload）——以前是静默压 nil，劣化成无限分配（arena exhausted abort）
# 或符号表缺项（undefined: null?）。
TEST_DEPS = tinyactor vendor $(TR_DECODE) $(DRIVER_DEPS) lib/bootstrap.tabc $(DEMO_MODS) $(MATH_MODS) $(TIME_MODS) $(BUFFER_MODS) $(PROCESS_MODS) $(ENCODING_MODS) $(RANDOM_MODS) $(TLS_MODS) $(SHA256_MODS) $(NET_MODS) $(IO_MODS) $(TIMER_MODS) $(INSPECT_MODS) $(COV_MODS) $(INT_MODS) $(FLOAT_MODS) $(JSON_MODS)

test-basic: $(TEST_DEPS)
	@bash test/run_basic_tests.sh

# GC stress runs both VMs: TA_GC_STRESS is a ta.h heap knob, and tavm uses
# that same heap/GC (issue #249). Measured on the backend pass: 18/18 pass, slowest
# case gc-pair-churn 100s vs the 300s per-attempt budget — no timeout cliff.
test-gc: $(TEST_DEPS)
	@bash test/run_gc_tests.sh

test-actor: $(TEST_DEPS)
	@bash test/run_actor_tests.sh

test-module: $(TEST_DEPS) build/file_list_dir_test$(MOD_SUFFIX) build/net_resolve_pending_test$(MOD_SUFFIX)
	@./build/file_list_dir_test$(MOD_SUFFIX)
	@./build/net_resolve_pending_test$(MOD_SUFFIX)
	@bash test/run_module_tests.sh

build/net_resolve_pending_test$(MOD_SUFFIX): test/module/net_resolve_pending_test.c lib/net.c $(OBJ) $(HDRS)
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $< $(filter-out $(OBJ_DIR)/main.o,$(OBJ)) -lpthread $(LDLIBS)

build/file_list_dir_test$(MOD_SUFFIX): test/module/file_list_dir_test.c lib/file.c $(OBJ) $(HDRS)
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $< $(filter-out $(OBJ_DIR)/main.o,$(OBJ)) -lpthread $(LDLIBS)

test-compiler: $(TEST_DEPS)
	@bash test/run_compiler_tests.sh

test-bootstrap: $(TEST_DEPS)
	@bash test/run_bootstrap_tests.sh

test-example: $(TEST_DEPS)
	@bash test/run_example_tests.sh

test-cli: $(TEST_DEPS)
	@bash test/run_cli_tests.sh

# kernel 自足纪律门（kl-kernel 步 1）：lib/*.ta + lib/bootstrap/*.ta 逐单元
# 冷 sig-cache 独立 build + 直 declaration 扫描。放 test 链（backend-gate 是
# Linux-only 的重语义门；这是结构门，双 OS 的 test job 都该看守）。
test-unit-gate: $(TEST_DEPS)
	@bash test/run_module_gate.sh

# opcode 编号镜像门：compile.ta 的 OP_*（权威）与 ta.h 的 LOP_*（C 侧镜像）
# 必须同号同名，退休槽必须具名（tools/check_opcode_mirrors.py）。纯文本检查，
# 秒级、双 OS 都跑 —— 放 test 链，漏改一边当天红。
test-opcode-mirror:
	@python3 tools/check_opcode_mirrors.py

# 步 2 逐模块 .kl + 链接门：链接 == 整 .kl 逐字节 + --from-kl 闭环。
# 同样放 test 链（结构/接缝门，双 OS 都该看守；backend-gate 留给重语义门）。
test-kl-link: $(TEST_DEPS)
	@bash test/run_kl_link_gate.sh

# 步 3 .kl 语义正例：--from-kl 编译 -> 运行 -> cmp（test/kl/*.kl）。
test-kl-sem: $(TEST_DEPS)
	@bash test/run_kl_sem_tests.sh

# runner 超时整树回收的回归门（issue #623）：被测物是 lib.sh 的
# run_with_timeout 本身，不依赖 tinyactor，~7s。双 OS 都跑——pgid/信号语义
# 正是平台差异所在。
test-kill-tree:
	@bash test/run_kill_tree_tests.sh

# 信号优雅停机回归门（issue #624）：长驻程序 SIGINT/SIGTERM + 多 worker
# 忙转中途 SIGINT，探针整体在 run_with_timeout 之下（打不停 = 124 = FAIL）。
# 依赖 TEST_DEPS：要编 .ta fixture 并跑 tavm。预算 ~6s。
test-signal: $(TEST_DEPS)
	@bash test/run_signal_tests.sh

# inspect 协议骨架门（P1-T1）：fixture 进程 serve_unix / serve(fd)，driver
# 用 net + json 走真实 UDS 校验 describe、错误码、半包、stop/退出收场。
test-inspect: $(TEST_DEPS) $(INSPECT_CTESTS)
	@bash test/run_inspect_tests.sh

# inspect 客户端门（P3-T6）：`tinyactor attach` 的三种形态（REPL / --json /
# 一次性命令）+ flame 的「谁开的谁关」+ 假服务端（protocol != 1）+ 坏参数。
# tools/inspect_client.tabc 先建好：交互式路径不该把编译算进用例的时间。
test-inspect-client: $(TEST_DEPS) tools/inspect_client.tabc
	@bash test/run_inspect_client_tests.sh

test-1m-actor: $(TEST_DEPS)
	@bash test/run_1m_actor.sh

# 1M actor 规模下 inspect 的响应/开销门（docs/inspect-design.md §6 场景
# 8/19/26/28/31）：要 ~1 GB RSS + 两趟 30s 稳态窗口，所以和 test-1m-actor
# 一样是 opt-in、不进 `make test`。判据与夹具见 test/run_1m_inspect.sh。
test-1m-inspect: $(TEST_DEPS)
	@bash test/run_1m_inspect.sh

test-gc-long: $(TEST_DEPS)
	@bash test/run_gc_long_tests.sh

# clang-format 版本护栏的正/负例（issue #263）：PATH shim 模拟错版本/对版本，
# 断言 guard 在任何格式化动作之前拦截错版本且不碰工作区。依赖 TEST_DEPS：
# 嵌套 make fmt 里的 ./tinyactor fmt 需要 tavm + driver.tabc（7b-3 fmt 再宿主）
# 与运行期 .so；TEST_DEPS 已全部包含。
test-fmt-guard: $(TEST_DEPS)
	@bash test/run_fmt_guard_tests.sh

# 教程课程门：docs/tour-lessons.js 里的课逐课编译 + 运行，比对 expected。
# 跑两条路：原生 `tinyactor run`，以及 wasm 真产物（Playground 在浏览器里跑的
# 就是它，同一个实例反复 callMain）。wasm 那份是 `make wasm` 现场编的、不入库
# ——没编过就只跑 native 路并说明；CI 的 Playground workflow 先编再跑，两条都测。
test-tour: $(TEST_DEPS)
	@node scripts/verify-lessons.mjs

# Playground 的 wasm 产物：docs/wasm/tinyactor-vm.{js,wasm}（.gitignore 忽略）。
# 需要 emcc（brew install emscripten）；部署由 .github/workflows/pages.yml 跑。
wasm: $(TEST_DEPS)
	@./scripts/build-wasm.sh






# 两种调用法都只有**一层**并发（细节见 test/pool.sh 头注释）：
#   make -j8 test  分类之间摊开，pool 检测到 jobserver 就退回串行。快：本机
#                  66s vs 115s，CI macos-latest 3m vs 8m01s。
#   make test      分类串行，并发在分类**内部**（用例摊到 TEST_JOBS 个 worker，
#                  默认核数封顶 8）。coverage-ta 这类在 recipe 里跑 test 的地方
#                  就是这条路，别处也可以不用 -j。
# TEST_JOBS=1 退回完全串行——定位单个用例或怀疑并发交互时用。
#
# TEST_CATEGORIES 是分片的唯一列表（test 与 test-shard 共用，没有第二份要
# 同步）。SHARDS=2 时 coverage-c 把它按 round-robin 拆成两片并行跑
# （重活 inspect / cli / compiler 天然摊开），这正是 CI 里 coverage-c
# 临界路径的来源——见 test-cov-shard。
TEST_CATEGORIES := test-basic test-gc test-actor test-module test-compiler \
	test-example test-cli test-unit-gate test-opcode-mirror test-kl-link \
	test-kl-sem test-kill-tree test-signal test-inspect test-inspect-client \
	test-fmt-guard test-tour
test: $(TEST_CATEGORIES)

# 第 SHARD 片（SHARDS 片中）：类别 i 取 i、i+SHARDS、i+2·SHARDS……
# test-bootstrap 不进分片——COV 路径里它固定跟 BOOTSTRAP_SHARD（默认 0）
# 那片跑一次；plain 路径不需要它（test-bootstrap 是独立目标）。
shard_categories = $(shell echo $(TEST_CATEGORIES) | tr ' ' '\n' | \
	awk -v s=$(SHARD) -v n=$(SHARDS) '(NR - 1) % n == s { printf "%s ", $$0 }')
# 用法：$(shard_categories)（依赖全局 SHARD/SHARDS，见 test-shard）
test-shard:
	@test '$(SHARDS)' != '' || { echo 'test-shard: 需要 SHARDS / SHARD（如 make test-shard SHARDS=2 SHARD=0）' >&2; exit 1; }
	@test '$(SHARD)' != '' || { echo 'test-shard: 需要 SHARDS / SHARD（如 make test-shard SHARDS=2 SHARD=0）' >&2; exit 1; }
	@test $(SHARD) -lt $(SHARDS) || { echo "test-shard: SHARD=$(SHARD) 越界（0..$(SHARDS)-1）" >&2; exit 1; }
	@echo "shard $(SHARD)/$(SHARDS): $(shard_categories)"
	$(MAKE) $(shard_categories)

# ============================================================
# Coverage targets
#   make coverage — one-stop: clean, COV=1 build, run `make test` in
#                   parallel under the instrumented build, merge
#                   profiles, print a report, write .lcov and HARD-FAIL
#                   when line coverage is below COV_MIN%
#   make test-cov — the same build + test run, without the merge/report
#
# The category list is `test`'s own — there is NO second list to keep in
# sync. Coverage differs from a plain `make test` by nothing but COV=1
# plus the two env vars below, so the test verdict and the coverage
# numbers always come from the same execution and can never drift apart.
#
# Requires llvm-profdata / llvm-cov (Homebrew LLVM) in PATH. Every test
# spawns its own VM process; LLVM_PROFILE_FILE uses %p so each process
# writes a separate .profraw that llvm-profdata merges afterwards.
# ============================================================
COV_TOOL     ?= llvm-cov
COV_PROFDATA ?= coverage/coverage.profdata
COV_LCOV     ?= coverage/coverage.lcov
# Hard CI gate: line coverage (LF/LH in the .lcov) must be >= COV_MIN%.
#
# Re-cal 2026-10-17 against the post-sink universe (str + file + os + net +
# timer sunk into non-instrumented lib/*.c, so tavm's own 11 files are the
# whole universe — see the COV block above). Both platforms were measured
# with the same target on the same commit:
#
#   macOS  (Apple clang, local)  84.18%  3114/3699
#   Linux  (ubuntu runner, CI)   84.40%  3137/3717
#
# Issue #250's ~2pp platform spread (macOS 77.79% vs Linux 79.83%) is gone,
# and its cause is now identified: the platform-conditional blocks of the
# then-instrumented src/net.c / tls.c / file.c / os.c — exactly the files the
# sinks moved out of the universe. What remains is 0.22pp at most, with two
# sources, both structural rather than a measurement bug:
#   * Linux LF is 18 lines larger — #ifdef-only lines in api/main/prof/
#     scheduler/vm, a few of which are covered.
#   * ta_inline.h: same 396 lines, Linux misses 7 fewer. The likely cause is
#     the clang version's inlining/line mapping of the static inline helpers:
#     the skip list is NOT a factor (SKIP_LIST in test/lib.sh is
#     unconditional, so both platforms skip the same 4 tests). Either way it
#     is measurement-side, not a difference in the code under test.
# So one floor fits both platforms; 81 = the WORSE reading (macOS, verified
# reproducible: two independent local runs both read 3114/3699) minus 3.2pp,
# i.e. ~118 lines of slack — ample for the ≤0.22pp platform spread and for
# run-to-run wobble (CI line counts have read 3134 and 3137 of 3717).
#
# History: 78 was the post-T4.5 floor (21-file / 5762-line universe, first
# readings Linux 77.94% / macOS 78.20%, later macOS 81.07%). The str sink
# (~655 well-covered lines) dropped the aggregate below it, so 75 was set
# 2026-10-12 as a temporary floor to unblock that change. The subsequent
# file/os/net/timer sinks raised the ratio instead (they removed
# platform-heavy lines), which is why this re-cal lands ABOVE 78.
#
# Ratchet policy: raise over time as tests improve; the plan is 85+ (1pp ≈ 37
# lines). Next step: 82-83 once the worse platform reads >= 85%. Bump the
# committed default; to preview a future threshold locally:
#   make coverage COV_MIN=85
#
# The floor is a single number on purpose: local macOS and CI run the same
# `make coverage` target and read within 0.15pp of each other, so "local
# FAILs, CI PASSes" (issue #250) can only mean a genuinely uncovered change.
COV_MIN      ?= 81
# %p keeps one .profraw per VM process. COV=1 builds exactly one
# instrumented binary — tavm (via `all`); the lib/*.c modules are compiled
# without instrumentation (see the COV block above), so tavm is the whole
# coverage universe.
COV_RUN_ENV := LLVM_PROFILE_FILE="$(CURDIR)/coverage/profraw/tavm-%p.profraw"

# C implementation coverage via LLVM instrumentation.
#
# test-bootstrap 也在列（C2 起）：编译半程的**重活**（driver 全闭包 + 292 KB
# .tabc + 420 KB .kl 文本）只在 G-B/G-D 里跑，而这类长跑把 tavm 自身
# 分配器/GC/解释器的冷路径也点亮了——覆盖率能看见它；`.kl` 路（--emit-kl /
# --from-kl）是编译路径上的真实执行面，不放进覆盖率跑就等于新加的门在覆盖率
# 宇宙里没跑过（lib/*.c 不插桩，COV=1 的宇宙只有 tavm 本身）。
test-cov:
	$(MAKE) clean
	$(COV_RUN_ENV) $(MAKE) COV=1 test test-bootstrap

# 分片版 test-cov（CI coverage-c 用）：类别走 test-shard 的 round-robin，
# test-bootstrap 固定跟 BOOTSTRAP_SHARD 片（重活，只在一片跑）。profraw
# 落点与整跑完全一致（coverage/profraw/），所以每片收尾后在本片内
# llvm-profdata merge 出 shard.profdata 交给 coverage-gate 汇总（ci.yml）。
test-cov-shard:
	$(MAKE) clean
	$(COV_RUN_ENV) $(MAKE) COV=1 $(shard_categories) \
		$(if $(filter $(SHARD),$(if $(BOOTSTRAP_SHARD),$(BOOTSTRAP_SHARD),0)),test-bootstrap)
	llvm-profdata merge -sparse coverage/profraw/*.profraw -o coverage/shard.profdata

# coverage: run the suite under COV=1, then gate on line coverage.
#
# Exactly one binary carries instrumentation (tavm — see COV_RUN_ENV
# above), so the lcov export/report is that binary alone: every instrumented
# file it maps (src/*.c, ta.h/ta_inline.h, src/main.c) lands in
# $(COV_LCOV) exactly once and the LF/LH sum the gate reads below covers the
# whole instrumented universe. The ignore regex drops build products
# (obj_/).
#
# coverage-gate 是报告+门本体，输入用 COV_PROFDATA_INPUT（profdata 列表）：
#   make coverage                — 整跑路径，输入是本机 profraw 全集
#   CI 汇总 job                  — 输入是各分片上传的 shard-*.profdata
# 两路同一份门代码，判据永不漂移。
coverage: test-cov
	$(MAKE) coverage-gate COV_PROFDATA_INPUT='coverage/profraw/*.profraw'

coverage-gate:
	@test -n "$(COV_PROFDATA_INPUT)" || { echo 'coverage-gate: 需要 COV_PROFDATA_INPUT' >&2; exit 1; }
	@mkdir -p $(dir $(COV_PROFDATA))
	@command -v llvm-profdata >/dev/null 2>&1 || { echo "llvm-profdata not found (install Homebrew LLVM; it also provides the clang used for the COV build)" >&2; exit 1; }
	@command -v $(COV_TOOL) >/dev/null 2>&1 || { echo "$(COV_TOOL) not found in PATH" >&2; exit 1; }
	llvm-profdata merge -sparse $(COV_PROFDATA_INPUT) -o $(COV_PROFDATA)
	$(COV_TOOL) export tavm -instr-profile=$(COV_PROFDATA) -format=lcov \
		-ignore-filename-regex='(^|/)obj_/' > $(COV_LCOV)
	$(COV_TOOL) report tavm -instr-profile=$(COV_PROFDATA) \
		-ignore-filename-regex='(^|/)obj_/'
	@line_pct=$$(awk -F: '/^LH:/{lh+=$$2} /^LF:/{lf+=$$2} END { if (lf > 0) printf "%.2f", lh * 100 / lf; else print "0" }' $(COV_LCOV)); \
	gate_fail=$$(awk -v p="$$line_pct" -v min="$(COV_MIN)" 'BEGIN { print (p + 0 < min) ? 1 : 0 }'); \
	echo "LINE COVERAGE: $$line_pct% (gate: >= $(COV_MIN)%)"; \
	if [ "$$gate_fail" = "1" ]; then \
		echo "COVERAGE GATE FAILED: $$line_pct% < $(COV_MIN)% — add tests before merging" >&2; \
		exit 1; \
	fi; \
	echo "COVERAGE GATE PASSED"
		@echo "COVERAGE OK: report above; lcov written to $(COV_LCOV)"

# ============================================================
# TA program coverage (`make coverage-ta`)
#
# `--cov` 是编译期插桩（lib/bootstrap/covinst.ta）：函数入口 + 每条语句 /
# match-arm 各拿一个计数器，id -> file:line 的侧表写进 <out>.covmap；
# 运行时 C 侧 sink（lib/cov.c）记账，进程退出时落 dump（TA_COV_DUMP_DIR）。
# 报告 = covmap × dump 的连接（tools/coverage_ta.py），HTML 视图
# tools/coverage_html.ta。
#
# 一次执行两分数据，判据与数字永不漂移（同 `make coverage` 的约定）：
#   * compiler 组：插桩版 driver 自己跑整套测试的计数 —— TA_DRIVER_BC 指到
#     插桩镜像，每个编译进程退出时 dump 到 $run_dir/programs/compiler-dumps；
#   * program 组：每个测试程序各自的插桩镜像 —— TA_COV_MAP_DIR 打开收集，
#     tinyactor 按镜像分目录收 map/dump（coverage id 是镜像局部的）。
# 两组按源码位置合并（tools/merge_coverage_ta.py）后再出报告。
#
# 硬门：函数入口覆盖率（报告第一行）>= COV_TA_MIN%。棘轮策略：随测试补强
# 往上抬。本地预演更高的阈值：make coverage-ta COV_TA_MIN=90
#
# 上面的 `timeout 1500` 是「卡死就快速失败」的上限，不是性能预算：插桩版 suite
# 跑的是全套测试，driver 换 Form 树 + 具名 record 之后编译每个测试都变慢了
# （本机 driver.ta 全量 build 8.6s → 12.2s，Linux CI 上插桩跑整套 ~8 分钟 →
# ~16 分钟）。上限跟着实测走，别让它变成巧合性的红。
#
# HTML 视图的源码清单（sources.txt）只收「本检出读过/该读的手写 .ta」：
#   * 本检出的绝对路径 —— 与 covmap 里记录的路径同形，测过的文件才能对上源码；
#   * 排除兄弟检出（.worktrees/，同一份仓库的其它 checkout）；
#   * 排除生成物（build/）与 kernfuzz 冻结语料（test/kernfuzz-frozen/，
#     tools/kernfuzz 生成的负例数据，不是给人读的源码）—— 它们占全仓 .ta 的
#     九成文件量，收进来只会让 HTML 慢一个数量级。
# 判据只吃 covmap（测到的位置），清单仅影响 HTML 呈现。
# ============================================================
COV_TA_MIN   ?= 85
.PHONY: coverage-ta
coverage-ta: $(TEST_DEPS)
	@set -e; \
	mkdir -p coverage/ta; \
	run_dir=$$(mktemp -d coverage/ta/run.XXXXXX); \
	mkdir -p "$$run_dir/tmp" "$$run_dir/programs"; \
	find "$(CURDIR)" -type f -name '*.ta' \
		-not -path '*/.git/*' -not -path '*/coverage/*' \
		-not -path '*/.worktrees/*' -not -path '*/build/*' \
		-not -path '*/kernfuzz-frozen/*' | sort > "$$run_dir/sources.txt"; \
	cp "$$run_dir/sources.txt" coverage/ta/coverage-ta-sources.txt; \
	./tinyactor build --cov lib/bootstrap/driver.ta "$(CURDIR)/$$run_dir/bootstrap.tabc"; \
	TA_DRIVER_BC="$(CURDIR)/$$run_dir/bootstrap.tabc" TA_COV_MAP_DIR="$(CURDIR)/$$run_dir/programs" TMPDIR="$(CURDIR)/$$run_dir/tmp" timeout 1500 $(MAKE) test; \
	python3 test/test_coverage_ta.py; \
	python3 tools/merge_coverage_ta.py "$(CURDIR)/$$run_dir/bootstrap.tabc.covmap" "$(CURDIR)/$$run_dir/programs/compiler-dumps" "$(CURDIR)/$$run_dir/programs" "$(CURDIR)/$$run_dir/merged.covmap" "$(CURDIR)/$$run_dir/merged-dumps"; \
	python3 tools/coverage_ta.py "$(CURDIR)/$$run_dir/merged.covmap" "$(CURDIR)/$$run_dir/merged-dumps" "$(CURDIR)/$$run_dir/report.txt"; \
	cp "$(CURDIR)/$$run_dir/report.txt" coverage/ta/report.txt; \
	TA_ACTOR_HEAP=268435456 ./tinyactor run tools/coverage_html.ta "$(CURDIR)/$$run_dir/merged.covmap" "$(CURDIR)/$$run_dir/merged-dumps" coverage/ta/coverage.html coverage/ta/misses.txt "$(CURDIR)/$$run_dir/sources.txt"; \
	cat "$(CURDIR)/$$run_dir/report.txt"; \
	echo "html report: coverage/ta/coverage.html (open in a browser)"; \
	echo "miss list:    coverage/ta/misses.txt (grep-able fn/line misses)"; \
	awk -v min="$(COV_TA_MIN)" 'NR == 1 { split($$4, coverage, "/"); pct = coverage[1] / coverage[2] * 100; printf "TA COVERAGE GATE: %.2f%% (minimum: %d%%)\n", pct, min; if (pct < min) exit 1 } END { if (NR == 0) exit 1 }' "$(CURDIR)/$$run_dir/report.txt"

# Sanitizer targets — only for GC tests
test-gc-asan: vendor
	$(MAKE) clean
	$(MAKE) ASAN=1
	bash test/run_gc_tests.sh

test-gc-tsan: vendor
	$(MAKE) clean
	$(MAKE) TSAN=1
	bash test/run_gc_tests.sh

# The category runner sequence both legacy sanitizer suites execute; they
# differ only in the sanitizer build (ASAN=1 / TSAN=1) and MOD_SUFFIX.
define SANITIZER_RUNNERS
bash test/run_basic_tests.sh
bash test/run_gc_tests.sh
bash test/run_actor_tests.sh
# json-mpc takes 169s under TSAN (vs 20s plain); 60s budget made it the
# only flake in the suite — the widening now lives in
# run_module_tests.sh (any instrumented build, MOD_SUFFIX non-empty).
bash test/run_module_tests.sh
bash test/run_compiler_tests.sh
bash test/run_bootstrap_tests.sh
bash test/run_example_tests.sh
endef

# Legacy full-suite sanitizer targets (run everything under sanitizer).
# The build line must include tavm: default VM is the backend chain since #246, clean
# wipes the binary, and without it every runner fails with "tavm not found".
# The backend runtime half then runs under ASAN/TSAN too (run_tavm spawns tavm).
#
# driver prereq（同 TEST_DEPS 的 file 目标）：fresh checkout 下 .tabc 缺失，
# run_tavm 懒重建会当场重建种子，CI 2 核 >180s 必被
# per-test 超时杀 → driver 永远建不出 → 每个测试重复冷重建直至 45min job 上限
# （coverage-c 同款死亡螺旋，2026-10-08 sanitizer job 首跑实测）。prereq 在
# recipe 的 clean 之前执行，clean 不删 driver 产物，plain 工具链建的 .tabc
# 与 sanitizer 无关（产物字节码相同；编译/运行半程都跑 tavm——ASAN=1 下
# tavm 即 asan 构建，sanitizer 覆盖比 7b-2 前更完整）。
# tavm 是 _asan/_tsan 标签构建（TA_MOD_TAG → 加载 lib/<mod>_asan.dylib 等），
# 但 SAN 只在下面的递归 make 里生效——若不在这里显式补 MOD_SUFFIX，export 的
# 就是空串，run_crash_tests.sh 会把 stub 模块命名为无标签的 lib/nodyslib.dylib，
# 与加载器查找的 lib/nodyslib_asan.dylib 错位（dylib-missing 误报）。
test-asan: export MOD_SUFFIX := _asan
test-asan: lib/bootstrap.tabc vendor
	$(MAKE) clean
	$(MAKE) ASAN=1 all
	$(SANITIZER_RUNNERS)

test-tsan: export MOD_SUFFIX := _tsan
test-tsan: lib/bootstrap.tabc vendor
	$(MAKE) clean
	$(MAKE) TSAN=1 all
	$(SANITIZER_RUNNERS)

# TSAN CI 门（issue #622）——权威并发安全门跑在 Linux CI 上（见 ci.yml 的
# tsan job），不在 macOS 本机跑。原因：macOS 的 TSAN 运行时（compiler-rt）
# 在多线程首次 TLS 实例化 / 信号路径上会集体饿死在全局 SlotLock，栈里没有
# 竞争对（plain 构建不挂死），属 llvm 已知问题族——所以本机 macOS 上
# 「TSAN 全绿」不能当并发安全的证明，「TSAN 挂死」也不能当被测代码有 bug
# 的证据。本机 TSAN 挂了先怀疑运行时，权威结论看 CI 的 tsan job。
#
# 与 test-tsan（全量 SANITIZER_RUNNERS）的差异是**裁剪**，不是另一套口径：
# 同样 TSAN=1 构建 + MOD_SUFFIX=_tsan，只是 runner 子集按「并发相关优先」
# 挑——CI job 墙钟预算 ~20 分钟，全量在 TSAN 下（比 plain 慢 2-3 倍，
# json-mpc 单例 169s）必然超预算。保留 basic（语言基线 + tls/io-fd 多线程
# 场景）/ gc（GC 与 worker 线程交界，sanitizer 最初就是为 GC 加的）/
# actor（multithread-* 池路径 + preempt，并发核心）/ module（C 模块在
# TSAN 下的 fd/process/buffer 路径）。裁掉 bootstrap / example / compiler：
# 纯编译器链路、单线程，无并发语义，但 TSAN 下编译慢得最重——丢它们是
# 有记录的取舍，不是静默丢覆盖。
test-tsan-ci: export MOD_SUFFIX := _tsan
test-tsan-ci: lib/bootstrap.tabc vendor
	$(MAKE) clean
	$(MAKE) TSAN=1 all
	bash test/run_basic_tests.sh
	bash test/run_gc_tests.sh
	bash test/run_actor_tests.sh
	bash test/run_module_tests.sh

# ============================================================
# kernfuzz fast ring (docs/kernel-fuzzing-design.md §9, DELIV-9)
#
#   make kernfuzz-fast — push-triggered quick ring, three sub-rings, all in
#   tools/kernfuzz/fast.ta:
#     1. differential: the frozen seed list (M-10) + this run's rolling seeds
#        (M-7): one source, two front ends, four collected phases compared
#     2. fmt idempotence over the same programs
#     3. tc frozen-negative replay (test/kernfuzz-frozen/tc-negative/)
#
#   Budget: the default scale covers a third to a half of the frozen seeds and
#   a 200-seed rolling window in ~80 s on a laptop (see the budget table in
#   docs/kernel-fuzzing-design.md §9).  KERNFUZZ_FAST_SCALE=1.0 runs the whole
#   frozen list; scale is a sampling knob, never a check list.
#
#   Exit semantics (§9): toolchain missing → "KERNFUZZ-SKIPPED" + exit 0;
#   any finding → exit 1.
#
#   Rolling-seed reproducibility check (same day+commit+counter → same
#   sequence):
#     ./tinyactor run tools/kernfuzz/fast.ta rolling-seeds \
#         --date $(shell date +%F) --counter 0 --count 5
# ============================================================

# tavm_asan: the recursive ASAN=1 invocation (obj_asan/ is separate from the
# plain obj dir, so the two builds coexist).  Built UNCONDITIONALLY before
# every kernfuzz run — make's dependency scan is the staleness gate, so a VM
# source change rebuilds it and an up-to-date binary costs a no-op scan.
# (The old 'only when missing' policy let a stale ASan VM run new-format
# bytecode: nightly 2026-09-29 produced 1082 phantom findings before the
# silent exit-0 / garbage-message mismatch was traced to the binary lag.)
# It is the ring's run-half base, same staleness rationale, same
# separate-output-name rule. The driver file target is the compile half's
# staleness gate.
#
# Module closure of every kernfuzz-* target = $(TEST_DEPS), not
# $(DRIVER_DEPS): the rings are TA programs that import C modules THEMSELVES
# on top of the compile half — tafuzz_arm → process/time, tafuzz_gen → sha256,
# snapshot/fast/tafuzz_reduce → file/os/str — so what they need is the
# test-program closure, which is exactly what $(TEST_DEPS) is. It also carries
# all four variants of every module, so the _asan dylibs the run half dlopens
# under ./tavm_asan are in it (staleness note below).
#
# P8 made this a CI-only red: moving the rings into TA added module imports
# (process, sha256) the targets never declared, and a developer tree whose
# dylibs were left over from an earlier `make test` stayed green while a clean
# checkout died on the first ring with
#   tavm: cannot load C module 'process' from lib/process.dylib
# Never spell the closure out per target — name the aggregate. The driver had
# this same loop closed once already, see the DRIVER_DEPS invariant above.
#
# Staleness rationale for the run half: compilation runs under the plain
# toolchain (module closure = $(DRIVER_DEPS), reached via lib/bootstrap.tabc),
# but every kernfuzz run half executes programs under ./tavm_asan, where the
# first reference to a module dlopens lib/<mod>_asan.dylib (main.c
# find_cfunc_autoload, TA_MOD_TAG=asan) — sexp at startup, then
# timer/net/cov/… as the seeds call into them.  Missing → loud "cannot load C
# module"; STALE → silent mixed-ABI garbage, which is the worse failure: only
# an ASAN=1 make rebuilds these dylibs with -fsanitize=address, and until that
# entered the freshness scan, none of the others did either.  After #401
# re-signed frag_calc_size(msg) → (msg, has_res), the 2026-10-28 nightly
# paired an old lib/timer_asan.dylib with the new VM and reported 7 phantom
# findings (frag_calc_size SEGV, teardown SEGV/BUS, hangs).
# kernfuzz-fast: the three rings (differential, fmt idempotence, frozen
# tc-negative replay) are TA (tools/kernfuzz/fast.ta) — no interpreter beyond
# the toolchain this target already builds. The ASan base above is still built
# first: ring 1 runs both arms on ./tavm_asan when it is there, and says
# KERNFUZZ-DEGRADED in its summary when it is not.
kernfuzz-fast: $(TEST_DEPS)
	@$(MAKE) --no-print-directory ASAN=1 tavm_asan || exit 1;
	./tinyactor run tools/kernfuzz/fast.ta --scale $${KERNFUZZ_FAST_SCALE:-0.4}

# kernfuzz-minimize: shrink one finding to a smaller program that fails the same
# way (docs/kernel-fuzzing-design.md §5.5) — the criterion is the ring's own
# verdict detail, not a golden diff, so a reduced program reproduces exactly what
# the ring saw.
#
#   make kernfuzz-minimize FINDING=build/kernfuzz/findings/mismatch:1a2b3c4d5e6f7a8b
#   make kernfuzz-minimize FINDING=... BUDGET=200    # a hang finding: it was
#                                                    # recorded under a budget,
#                                                    # reproduce it under that
#
# The result lands in <FINDING>/reduced/<category>:<sig>/ in the finding tree's
# own layout (prog.ta, the four phase streams, meta.json), so a reduced program
# is a finding the ring reads the same way. A finding whose program no longer
# differs between the arms is refused (exit 1, nothing written): reducing a stale
# finding to nothing proves nothing. Toolchain missing → KERNFUZZ-SKIPPED + 0,
# like the rings.
kernfuzz-minimize: $(TEST_DEPS)
	@test -n "$(FINDING)" || { echo "usage: make kernfuzz-minimize FINDING=<finding dir> [BUDGET=<ms>]" >&2; exit 2; }
	./tinyactor run tools/kernfuzz/tafuzz_reduce.ta --finding $(FINDING) $(if $(BUDGET),--budget $(BUDGET),)

# Verify regenerated frozen AST snapshots match the committed corpus.
# 断言用 `git status --porcelain -- test/kernfuzz-frozen/` 非空即红：参照系是
# HEAD（已提交状态），因此改过的快照、删掉的快照、以及 `git diff` 看不见的
# 「新语料漏入库的快照」全都算。新语料冻结流程：跑本目标 → git add
# test/kernfuzz-frozen/ → commit，之后复跑本目标才会绿。
# 重生成器是 TA（tools/kernfuzz/snapshot.ta，`./tinyactor run` 直接跑）：本 gate
# 不再需要额外的解释器，CI 也不装。
# $(TEST_DEPS)：gate = `tinyactor run` ×106（入口 + 105 语料，编译半程 dlopen
# lib/sexp），fresh clone 直跑本目标必须先建出运行期模块——#275 把 $(TARGET)
# 换成 tavm 时丢了这条传递依赖，coverage-c 语料全撞 arena abort。这里是同一类
# 依赖的第二次：snapshot.ta 自己 import 了 tafuzz_arm（→ process/time）与
# file/os/str，只带 $(DRIVER_DEPS) 时干净树上第一句就
# `tavm: cannot load C module 'process'`。
kernfuzz-snapshot-check: $(TEST_DEPS)
	@./tinyactor run tools/kernfuzz/snapshot.ta || exit 1
	@if [ -n "$$(git status --porcelain -- test/kernfuzz-frozen/)" ]; then \
		echo "冻结快照与已提交状态（HEAD）不一致 —— 重生成后 git add + commit test/kernfuzz-frozen/：" >&2; \
		git status --porcelain -- test/kernfuzz-frozen/ >&2; \
		exit 1; \
	fi

# ============================================================
# kernfuzz nightly ring (docs/kernel-fuzzing-design.md §9, DELIV-10)
#
#   make kernfuzz-nightly — the fast ring's three sub-rings at full scale, plus
#   a longer rolling tail. Not a second orchestrator: the composition the
#   Python ring used to do (golden full pass, GC sequential diff, message
#   multiset, TSan chaos) went offline with P8, and what survived is the
#   differential/fmt/tc triple — so the slow ring is one more invocation of
#   tools/kernfuzz/fast.ta, not another program.
#     1. differential: 300 frozen seeds + 700 rolling seeds (M-7)
#     2. fmt idempotence over the same 1000 programs
#     3. tc frozen-negative replay: all 1,418 cases (scale 1.0 — the corpus is
#        the ceiling; generating fresh negatives went with the generator)
#
#   Exit semantics (§9, same as fast): any finding → exit 1; all green → exit 0
#   and the rolling counter advances, so tomorrow's batch differs. Toolchain
#   missing → 0 with KERNFUZZ-SKIPPED, as in fast: this ring runs daily on a
#   stock runner, and a missing binary is never a finding.
#
#   One counter (build/kernfuzz/rolling-counter), shared with fast: the two
#   rings draw from one sequence, so the nightly tail never overlaps what the
#   midnight push already ran. Same commit + date + counter → same seed block
#   (M-7 reproducible).
#
#   Shrink for a local dry run:
#     make kernfuzz-nightly KERNFUZZ_NIGHTLY_COUNT=20
# ============================================================

kernfuzz-nightly: $(TEST_DEPS)
	@$(MAKE) --no-print-directory ASAN=1 tavm_asan || exit 1;
	./tinyactor run tools/kernfuzz/fast.ta --scale 1.0 --count $${KERNFUZZ_NIGHTLY_COUNT:-700}

# Bootstrap（7c-1 换锚）：旧链「tavm + bootstrap.tabc 重编 build.ta」随
# codegen/.tabc 世界删除；新自举锚 = 入库的 bootstrap.tabc 种子。
# 本目标 = 用现有种子自重建 driver 全闭包并原地写回：改过 lib/bootstrap/*.ta
# 或 test/backend/*.ta 源码后跑它，产出新种子提交入库；固定点 gate 由
# `make test-bootstrap` 把重建产物与入库种子逐字节比对（连跑两遍产物
# 一致 = fixed point，AGENTS 约定的语义原样保留）。
# 同一趟里也写 .kl 快照（lib/bootstrap/driver.kl，本地产物不入 git）：它与种子
# **同一次重建**产出，所以共用这一条 recipe，且两者都在编译成功后才
# `mv` 落位（失败留下的是旧的一对，不会出现「新文本 + 旧种子」的错位）。
# 两个产物各有自己的规则 ⇒ `-j` 下这条 recipe 可能被并行调起两次，所以临时
# 路径带 PID 后缀（共用固定名会互相覆写）；内容确定，谁后 `mv` 都一样。
#
# driver 镜像宿主在安装树里跑（link 期 dlopen lib/ 相对 CWD，同 CLI 的
# build_tavm 约定；参数已是绝对路径，换 CWD 无副作用）。模块解析的根由
# 入口文件位置推出（入口是 lib/bootstrap/driver.ta ⇒ 根 = 本仓库），不读
# cwd、不读环境变量（docs/modules.md §2），所以编 driver 自己是
# 天然的安装树内构建。
#
# A3 pipeline-safety: a pipe (`make bootstrap 2>&1 | tail -1`) reports the
# LAST command's status (tail → 0), masking a real failure. The recipe never
# trusts a pipeline exit code; it verifies the real compile result internally
# (artifact non-empty before mv) and prints an unambiguous verdict as its
# LAST line, so a piped `tail -1` still shows the truth. Callers that need a
# guaranteed-correct status must use `set -o pipefail` (GitHub Actions does
# by default) or PIPESTATUS.
bootstrap: $(DRIVER_DEPS) vendor
		@bc=lib/bootstrap.tabc; \
	kl=lib/bootstrap/driver.kl; \
	tmpbc=lib/.bootstrap.rebuild.$$$$; \
	tmpkl=lib/.bootstrap.rebuild.kl.$$$$; \
	test -s $$bc || { echo "BOOTSTRAP FAILED: seed $$bc missing (入库产物) — git checkout -- $$bc" >&2; exit 1; }; \
	rm -f $$tmpbc $$tmpkl; \
	./tavm -q $$bc --emit-kl $$tmpkl lib/bootstrap/driver.ta $$tmpbc "" || { rm -f $$tmpbc $$tmpkl; echo "BOOTSTRAP FAILED: self-rebuild errored" >&2; exit 1; }; \
	test -s $$tmpbc || { rm -f $$tmpkl; echo "BOOTSTRAP FAILED: self-rebuild produced no artifact" >&2; exit 1; }; \
	test -s $$tmpkl || { rm -f $$tmpbc; echo "BOOTSTRAP FAILED: self-rebuild wrote no .kl snapshot" >&2; exit 1; }; \
	mv -f $$tmpbc $$bc; \
	mv -f $$tmpkl $$kl; \
	echo "BOOTSTRAP OK: wrote $$bc + $$kl"

# ============================================================
# Formatting targets
#   make fmt       — format all C/C++ (clang-format) and lib/*.ta (tinyactor)
#   make fmt-check — verify both are properly formatted (exit 1 if not)
#
# 版本护栏（issue #263）：CI 的 fmt-check 只在 macOS job 跑，钉 brew
# llvm@18（18.1.8）。PATH 里另一个 major 版本跑一次 make fmt 就会把
# vm.c 宏续行 \ 的列对齐重写成纯空白 churn。因此 fmt/fmt-check
# 都前置依赖 fmt-version-check：版本不符在任何格式化动作之前直接失败。
# ============================================================
CLANG_FORMAT_MAJOR := 18

.PHONY: fmt-version-check
fmt-version-check:
	@if ! command -v clang-format >/dev/null 2>&1; then \
		echo "ERROR: clang-format not found (fmt version guard expects $(CLANG_FORMAT_MAJOR).x)" >&2; \
		echo 'install: brew install llvm@18 && PATH="$$(brew --prefix llvm@18)/bin:$$PATH" make fmt' >&2; \
		exit 1; \
	fi; \
	actual="$$(clang-format --version 2>&1)"; \
	major="$$(printf '%s\n' "$$actual" | grep -oE '[0-9]+\.[0-9]+' | head -n 1 | cut -d. -f1)"; \
	if [ "$$major" != "$(CLANG_FORMAT_MAJOR)" ]; then \
		echo "ERROR: clang-format version mismatch — fmt guard refuses to format" >&2; \
		echo "  expected: $(CLANG_FORMAT_MAJOR).x (CI fmt-check: brew llvm@18 = 18.1.8)" >&2; \
		echo "  actual:   $$actual" >&2; \
		echo 'install: brew install llvm@18 && PATH="$$(brew --prefix llvm@18)/bin:$$PATH" make fmt' >&2; \
		exit 1; \
	fi

fmt: fmt-version-check tinyactor tavm lib/bootstrap.tabc vendor
	@find . -path "./.tinyactor-build*" -prune -o -type f \( -name "*.c" -o -name "*.h" -o -name "*.cpp" -o -name "*.hpp" \) \
		-not -path "./.git/*" -not -path "./.vscode/*" \
		-exec clang-format -i {} \;
	@for f in lib/*.ta lib/bootstrap/*.ta; do ./tinyactor fmt "$$f"; done
	@echo "C/C++ and lib/*.ta formatted"

fmt-check: fmt-version-check tinyactor tavm lib/bootstrap.tabc
	@echo "Checking code formatting..."
	@out="$$(find . -path "./.tinyactor-build*" -prune -o -type f \( -name "*.c" -o -name "*.h" -o -name "*.cpp" -o -name "*.hpp" \) \
		-not -path "./.git/*" -not -path "./.vscode/*" \
		-exec clang-format --dry-run --Werror {} \; 2>&1)"; \
	if [ -n "$$out" ]; then \
		echo "$$out"; \
		echo "FORMAT VIOLATIONS FOUND (run 'make fmt')" >&2; \
		exit 1; \
	fi
	@for f in lib/*.ta lib/bootstrap/*.ta; do \
		if ! ./tinyactor fmt --check "$$f" >/dev/null; then \
			echo "fmt-check FAILED: $$f (run 'make fmt')" >&2; \
			exit 1; \
		fi; \
	done

tools/trace_decode: tools/trace_decode.c
	$(CC) $(WARN_FLAGS) -O2 -o $@ $<

