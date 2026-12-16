#!/bin/bash
# test/run_crash_tests.sh — crash visibility tests (issue #28).
#
# Verifies that runtime crashes are observable:
#   a) an actor's div-zero crash prints a CRASH report to stderr (pid,
#      reason symbol, stack frames leaf..root) while the main process
#      survives and the program still exits 0;
#   b) a main-process crash makes the VM exit non-zero;
#   c) a normal program exits 0 with no CRASH on stderr;
#   d) exhausting the process table aborts with a diagnostic instead of
#      corrupting the heap past procs[] (issue #129);
#   e) exhausting an actor's heap arena aborts with a diagnostic instead of
#      returning a half-built value (issue #136);
#   f) a single allocation larger than the arena is rejected the same way;
#   g) a C-function call the host cannot resolve aborts with a diagnostic
#      naming the symbol and the module (issue #203).
#   h) a lazy-dylib module that fails to load (file absent / no
#      vm_load_self / function not provided) aborts at load time with a
#      diagnostic naming the module, the file and the reason (issue #281).
#   i) the compiler's own dylib: lib/sexp.dylib is missing while compiling
#      -> the same load-time diagnostic, not the silent arena exhaustion
#      issue #281 originally reported (regression for the compiler path).
#      The loader resolves lib/<mod>.<ext> next to the host executable only
#      (src/main.c find_cfunc_autoload -> host_module_path), so the scratch
#      dir gets its own copy of tavm: with the repo tavm the lookup would
#      find the repo's lib/sexp and the case could never go red.
#
# Normal category runners (run_test in lib.sh) assert exit 0 and only
# check stdout, so these cases need bespoke assertions (stderr content +
# exit codes). Sourced by test/run_actor_tests.sh after lib.sh and invoked
# via run_crash_tests, so the shared PASSED/FAILED counters stay in one
# process. Can also be run directly: bash test/run_crash_tests.sh

run_crash_tests() {
  local crash_dir="$SCRIPT_DIR/crash"

  # --- run_crash_case: run a .ta via tinyactor run，捕 rc + 日志 ----------
  # 7c-1 翻转：.tabc 构建世界删除——编译+运行统一走 tinyactor run（lisp
  # 双轨：driver 编译半程 → tavm 运行半程）。CRASH 报告（scheduler.c
  # proc_die 共享）与退出码语义不变；lisp 图的帧名/行走靠 main.c 注册的
  # walk_stack/fn_name 钩子（ta.h VM 字段，默认 NULL = vm.c 同享实现）。
  # run_env（可选）仍前缀到运行命令（进程表上限等 env knob）。
  # Sets CRASH_RC / CRASH_EXPECT / CRASH_ERRLOG / CRASH_OUTLOG / CRASH_ID
  # for the assertion helpers below.
  run_crash_case() {
    local id="$1" file="$2" expect_rc="$3" run_env="${4:-}"
    local outlog=$(mktemp "${TMPDIR:-/tmp}/crash_${id}_$$XXXXXX.out")
    local errlog=$(mktemp "${TMPDIR:-/tmp}/crash_${id}_$$XXXXXX.err")

    TOTAL=$((TOTAL + 1))
    printf "  %-50s " "$id:"

    local run_rc=0
    run_with_timeout 60 bash -c "cd '$PROJECT_DIR' && $run_env '$TINYACTOR' run '$file'" >"$outlog" 2>"$errlog"
    run_rc=$?

    CRASH_RC=$run_rc
    CRASH_EXPECT=$expect_rc
    CRASH_ERRLOG=$errlog
    CRASH_OUTLOG=$outlog
    CRASH_ID=$id
    return 0
  }

  # --- assertion helpers (consume the CRASH_* globals) ---
  crash_ok() {
    echo -e "${GREEN}✅ PASS${NC}"
    PASSED=$((PASSED + 1))
    rm -f "$CRASH_OUTLOG" "$CRASH_ERRLOG"
  }

    crash_fail() {
    local why="$1"
    echo -e "${RED}❌ FAIL${NC} ($why) — actual rc=$CRASH_RC"
    sed 's/^/      | /' "$CRASH_ERRLOG"
    FAILED=$((FAILED + 1))
    FAILED_TESTS+=("crash $CRASH_ID ($why)")
    rm -f "$CRASH_OUTLOG" "$CRASH_ERRLOG"
  }

  assert_exit() { [ "$CRASH_RC" -eq "$CRASH_EXPECT" ]; }

  assert_stderr_has() { # needles... — every one must appear in stderr
    local n
    for n in "$@"; do
      grep -qF "$n" "$CRASH_ERRLOG" || return 1
    done
    return 0
  }

  assert_stderr_lacks() { # needles... — none may appear in stderr
    local n
    for n in "$@"; do
      grep -qF "$n" "$CRASH_ERRLOG" && return 1
    done
    return 0
  }

  # ---------------------------------------------------------------
  # (a) actor div-zero crash: report on stderr, main survives, rc=0
  # ---------------------------------------------------------------
      run_crash_case "actor-crash" "$crash_dir/actor-crash.ta" 0
  if assert_exit && assert_stderr_has "CRASH pid" "'divzero" "at crasher"; then
    crash_ok
  else
    crash_fail "expected rc=0, stderr CRASH report with pid + 'divzero + crasher frame"
  fi

  # ---------------------------------------------------------------
  # (a3) actor modulo-by-zero crash: same 'divzero contract via the
  #      % opcode handler (the / cases never execute CASE_OP_MOD).
  # ---------------------------------------------------------------
  run_crash_case "actor-crash-mod" "$crash_dir/actor-crash-mod.ta" 0
  if assert_exit && assert_stderr_has "CRASH pid" "'divzero" "at crasher" \
     && grep -qF "main alive" "$CRASH_OUTLOG"; then
    crash_ok
  else
    crash_fail "expected rc=0, stderr CRASH report with pid + 'divzero + crasher frame, main alive on stdout"
  fi

  # ---------------------------------------------------------------
  # (a2) dynamic non-int % operand: actor dies with 'arithtype, main
  #      survives (issue #158 — previously read the NaN-box payload as
  #      an int: garbage result or spurious 'divzero).
  # ---------------------------------------------------------------
  run_crash_case "mod-type-crash" "$crash_dir/mod-type-crash.ta" 0
  if assert_exit && assert_stderr_has "CRASH pid" "'arithtype" "at crasher" \
     && grep -qF "main alive" "$CRASH_OUTLOG"; then
    crash_ok
  else
    crash_fail "expected rc=0, stderr CRASH report with pid + 'arithtype + crasher frame, main alive on stdout"
  fi

  # ---------------------------------------------------------------
  # (a4) car/cdr of a runtime nil: 'cartype / 'cdrtype, not the silent
  #      nil of issue #236. Both actors die isolated, main survives.
  # ---------------------------------------------------------------
  run_crash_case "car-cdr-nil-crash" "$crash_dir/car-cdr-nil-crash.ta" 0
  if assert_exit && assert_stderr_has "CRASH pid" "'cartype" "at head" "'cdrtype" "at tail" \
     && grep -qF "main alive" "$CRASH_OUTLOG"; then
    crash_ok
  else
    crash_fail "expected rc=0, stderr CRASH reports with 'cartype/'cdrtype + culprit frames, main alive on stdout"
  fi

  # ---------------------------------------------------------------
    # (b) main process crash: host exits non-zero + report
  # ---------------------------------------------------------------
    run_crash_case "main-crash" "$crash_dir/main-crash.ta" 1
  if assert_exit && assert_stderr_has "CRASH pid" "'divzero" "at main"; then
    crash_ok
  else
    crash_fail "expected rc=1, stderr CRASH report with pid + 'divzero + main frame"
  fi

  # ---------------------------------------------------------------
  # (b2) main crashes while an actor is parked in recv: the main-death
  #      path must reap the parked waiter (no hang) and still exit
  #      non-zero with the crash report.
  # ---------------------------------------------------------------
    run_crash_case "main-crash-orphan" "$crash_dir/main-crash-orphan.ta" 1
  if assert_exit && assert_stderr_has "CRASH pid" "'divzero" "at main"; then
    crash_ok
  else
    crash_fail "expected rc=1, stderr CRASH report with pid + 'divzero + main frame"
  fi

  # ---------------------------------------------------------------
  # (b3) call site with too few arguments: the compile-time net left the
  #      backend (arity checks belong to typecheck, issue #376 — and
  #      typecheck only covers the too-many direction), so the VM's CALL
  #      fn_args check is what keeps it loud instead of reading a stale
  #      slot.
  # ---------------------------------------------------------------
    run_crash_case "arity-mismatch" "$crash_dir/arity-mismatch.ta" 1
  if assert_exit && assert_stderr_has "arity mismatch"; then
    crash_ok
  else
    crash_fail "expected rc=1, stderr 'arity mismatch' from the VM CALL check"
  fi

  # ---------------------------------------------------------------
  # (b4) spawn with an Atom instead of a function value: since
  #      issue #469 there is no `spawn('name)` special case in either
  #      backend, so the Atom reaches LB_SPAWN as a payload and the VM
  #      says so loudly instead of spawning nothing.
  # ---------------------------------------------------------------
  run_crash_case "spawn-atom" "$crash_dir/spawn-atom.ta" 1
  if assert_exit && assert_stderr_has "spawn on non-closure"; then
    crash_ok
  else
    crash_fail "expected rc=1, stderr 'spawn on non-closure' (issue #469: no 'name special case)"
  fi

  # ---------------------------------------------------------------
  # (b6) str.sym_to_str on a non-Symbol that only exists at runtime (the
  #      recv boundary is dynamically typed): dies with 'symtostrtype and
  #      the offender named as a type name, not a raw tag pattern — and no
  #      silent nil + exit 0 (issue #569).
  # ---------------------------------------------------------------
  run_crash_case "sym-tostr-type-crash" "$crash_dir/sym-tostr-type-crash.ta" 1
  if assert_exit && assert_stderr_has "expected Symbol, got Int" "'symtostrtype" \
     && assert_stderr_lacks "tag=0x" "raw=0x"; then
    crash_ok
  else
    crash_fail "expected rc=1, stderr 'expected Symbol, got Int' + CRASH 'symtostrtype, no tag=/raw= bit-patterns (issue #569)"
  fi

    # ---------------------------------------------------------------
  # (b7) a json value accessor fed a non-Json value (a plain TA value,
  #      e.g. an unwrapped payload): a program bug, not a data shape —
  #      aborts parse_or_fail-style ("not a Json value", on stdout like
  #      every other json diagnostic) + 'divzero CRASH on stderr, rc=1,
  #      not the silent nil + exit 0 (issue #571).
  # ---------------------------------------------------------------
  run_crash_case "json-accessor-nonjson-crash" "$crash_dir/json-accessor-nonjson-crash.ta" 1
  if assert_exit && assert_stderr_has "CRASH pid" "'divzero" \
     && grep -qF "json.string_value: not a Json value" "$CRASH_OUTLOG"; then
    crash_ok
  else
    crash_fail "expected rc=1, 'not a Json value' on stdout + CRASH on stderr (issue #571)"
  fi

    # ---------------------------------------------------------------
  # (b8) worker-thread os.exit: the exit funnel (#638) must finalize the
    #      run (join only on main, skip the funnel-resident winner via
  #      exiting_mask) and let the winner _exit with its own code —
  #      rc=3, no hang, no spurious "tavm:" diagnostic. Regression for
  #      the post-review races A3 (main-thread loser must still finalize)
  #      and A5 (join must not reach a funnel-resident worker); the
  #      multi-winner stress lives in the PR #641 description.
  # ---------------------------------------------------------------
  run_crash_case "worker-os-exit" "$crash_dir/worker-os-exit.ta" 3 "NWORKERS=4"
  if assert_exit && assert_stderr_lacks "tavm:" "CRASH"; then
    crash_ok
  else
    crash_fail "expected rc=3 with no hang and no tavm:/CRASH diagnostic (exit funnel)"
  fi

  # ---------------------------------------------------------------
  # (c) normal program: rc=0, no CRASH on stderr
  # ---------------------------------------------------------------
  run_crash_case "normal-exit" "$crash_dir/normal-exit.ta" 0
  if assert_exit && assert_stderr_lacks "CRASH"; then
    crash_ok
  else
    crash_fail "expected rc=0 and no CRASH on stderr"
  fi

  # ---------------------------------------------------------------
  # (d) process-table exhaustion: spawning past the pids table cap must
  #     abort with a diagnostic, not corrupt the heap past procs[].
  #     TA_MAX_PROCS shrinks the table for the RUN only (4th arg) so this
  #     needs 16 spawns rather than a million.
  # ---------------------------------------------------------------
  run_crash_case "pid-space" "$crash_dir/pid-space.ta" 134 "TA_MAX_PROCS=16"
  if assert_exit && assert_stderr_has "process table exhausted"; then
    crash_ok
  else
    crash_fail "expected rc=134 and a 'process table exhausted' diagnostic"
  fi

  # ---------------------------------------------------------------
  # (e) actor heap arena exhaustion: a live set that cannot fit in a tiny
  #     TA_ACTOR_HEAP must kill the actor with 'oom + a crash report, not
  #     return a truncated structure. This program exhausts MAIN's arena,
  #     so the VM exits 1 (main crashed). TA_ACTOR_HEAP shrinks the arena
  #     for the RUN only (4th arg), so this needs 20000 pairs (~320 KiB)
  #     rather than 64 MiB.
  # ---------------------------------------------------------------
  run_crash_case "arena-exhausted" "$crash_dir/arena-exhausted.ta" 1 "TA_ACTOR_HEAP=65536"
  if assert_exit && assert_stderr_has "actor heap arena exhausted" "'oom" "at build" \
     "arena walk:" "largest: pair"; then
    crash_ok
  else
    crash_fail "expected rc=1 and an 'oom crash report with arena stats + autopsy"
  fi

  # ---------------------------------------------------------------
  # (f) one object bigger than the whole arena (f): same fatal, raised by
  #     the allocation itself rather than by a stack/heap collision.
  # ---------------------------------------------------------------
  run_crash_case "arena-oversized" "$crash_dir/arena-oversized.ta" 1 "TA_ACTOR_HEAP=64K"
  if assert_exit && assert_stderr_has "actor heap arena exhausted" "does not fit" "'oom" \
     "arena walk:" "largest: string"; then
    crash_ok
  else
    crash_fail "expected rc=1 and an 'oom crash report naming the oversized alloc"
  fi

  # ---------------------------------------------------------------
  # (f2) actor OOM isolation: an actor that exhausts ITS OWN arena dies
  #      with 'oom while main and an independent survivor keep running.
  #      Before isolation this aborted the whole process.
  # ---------------------------------------------------------------
  run_crash_case "actor-oom-isolation" "$crash_dir/actor-oom-isolation.ta" 0 "TA_ACTOR_HEAP=65536"
  if assert_exit && assert_stderr_has "actor heap arena exhausted" "'oom" && \
     grep -qF "survivor alive" "$CRASH_OUTLOG" && grep -qF "oom isolated" "$CRASH_OUTLOG" && \
     grep -qF "main alive" "$CRASH_OUTLOG"; then
    crash_ok
  else
    crash_fail "expected rc=0, survivor/main alive on stdout, 'oom crash + DOWN on stderr"
  fi

  # ---------------------------------------------------------------
  # (f3) OOM autopsy: the 'oom report says what the dying actor held —
  #      the mailbox (off-heap fragments, the one thing the arena cap does
  #      not bound) and the arena walk (per-type bytes + the largest
  #      objects). 200 queued 1 KiB messages + a list of pairs.
  # ---------------------------------------------------------------
  run_crash_case "oom-with-mailbox" "$crash_dir/oom-with-mailbox.ta" 0 "TA_ACTOR_HEAP=65536"
  if assert_exit && assert_stderr_has "actor heap arena exhausted" "'oom" \
     "mailbox 200 msgs / " "arena walk:" "largest: pair" && \
     grep -qF "oom isolated" "$CRASH_OUTLOG"; then
    crash_ok
  else
        crash_fail "expected rc=0 plus a 'oom report with mailbox bytes and an arena walk"
  fi

    # ---------------------------------------------------------------
  # (f4) 'oom 现场 #2 — 一次进不去的拷贝：死的是刚 spawn 的空 arena actor，
  #      arena walk 无从下手（assert_stderr_lacks 就是这条契约），能说的是
  #      这次拷贝本身：need + copy tree/dedup + 谁 spawn 的（栈帧）+ 剖开
  #      这棵树（TA_COPY_SKETCH=1：逐孩子字节数，看出 record 里哪个字段重）。
  #      见 test/crash/oom-incoming-too-big.ta 的注释。
  # ---------------------------------------------------------------
  run_crash_case "oom-incoming-too-big" "$crash_dir/oom-incoming-too-big.ta" 134 \
    "TA_ACTOR_HEAP=64K TA_COPY_SKETCH=1"
      if assert_exit && assert_stderr_has "actor heap arena exhausted" \
     "cannot reserve arena room for an incoming copy" "need " "cap 64 KiB" \
     "copy tree:" "copy tree dedup:" "largest: string" \
     "copy asked by pid " "at main (fn " \
     "sketch (TA_COPY_SKETCH=1" "16.0 KiB" "Five" && assert_stderr_lacks "arena walk:"; then
    crash_ok
  else
    crash_fail "expected rc=134 plus a fatality naming the copy (need + tree + dedup + asker frames + sketch)"
  fi

  # ---------------------------------------------------------------
  # (f5) need 别把立即数算成钱：一个只抓立即数的闭包（need 46 KiB）在 96 KiB
  #      cap 下必须起得来。修前每个立即数按 TA_HEAP_MIN_OBJECT 记账，
  #      4681 个立即数多算 75 KiB → need 122 KiB → 误杀。见
  #      test/crash/oom-copy-immediates-free.ta 的注释。
  # ---------------------------------------------------------------
  run_crash_case "oom-copy-immediates-free" "$crash_dir/oom-copy-immediates-free.ta" 0 "TA_ACTOR_HEAP=96K"
  if assert_exit && grep -qF "ok" "$CRASH_OUTLOG" && assert_stderr_lacks "fatal:"; then
    crash_ok
  else
    crash_fail "expected rc=0: immediates must not be charged against the copy's arena room"
  fi

  # ---------------------------------------------------------------
  # (g) unresolvable C function — now a COMPILE-time error, so it is no
  #     longer a crash case. Since S4 the host modules have no permissive
  #     dotted-call path: an undeclared cov.nosuchop is rejected by the
  #     typechecker (E0004, see test/compiler/host-module-undeclared-errors.ta)
  #     before any image exists. The runtime "symbol absent from a module
  #     that did load" diagnostic (issue #203) is still covered — by the
  #     (h4) `stale` case below, whose prebuilt image declares the symbol
  #     and whose stub dylib does not export it ("provides no ...").
  # ---------------------------------------------------------------

  # ---------------------------------------------------------------
  # (h) lazy-dylib load failures (issue #281; ABI checks #264 E3): five
  #     sandboxed lib/ states must each abort at LOAD time with a
  #     diagnostic naming the module, the attempted file and the reason —
  #       (h1) library file absent,
  #       (h2) library without the vm_load_self entry point,
  #       (h3) entry point present but no ABI probe (pre-versioning
  #            build, ta.h predating #264 E3),
  #       (h4) loads but does not provide the function (stale build /
  #            misspelled name),
  #       (h5) ABI probe reports a different version than the VM.
  #     The loader resolves lib/<mod>.<ext> next to the host executable
  #     only (src/main.c host_module_path), so each case builds a scratch
  #     install root: a copy of tavm plus a controlled lib/ — the repo's
  #     own dylibs are never touched, and the cases run on CI whether or
  #     not any lib/*.dylib was built there.
  # ---------------------------------------------------------------
      local dylib_ta="$crash_dir/dylib-missing-errors.ta"
  local dylib_bc dylib_out dylib_err dylib_ext dylib_ok=1 dylib_bad=""
  case "$(uname)" in Darwin) dylib_ext=dylib ;; *) dylib_ext=so ;; esac
  # Per-config module infix, exported by the Makefile (plain / _cov / _asan /
  # _tsan). The loader looks up lib/<mod>$(MOD_SUFFIX).<ext>, so stubs must use
  # the same name — tag logic stays in the Makefile, not re-derived here.
  local dylib_mod="nodyslib${MOD_SUFFIX}"
  dylib_bc=$(mktemp "${TMPDIR:-/tmp}/dylib_missing_$$XXXXXX.tabc")
  dylib_out=$(mktemp "${TMPDIR:-/tmp}/dylib_missing_$$XXXXXX.out")
  dylib_err=$(mktemp "${TMPDIR:-/tmp}/dylib_missing_$$XXXXXX.err")

  TOTAL=$((TOTAL + 1))
  printf "  %-50s " "dylib-missing:"

  if bash -c "cd '$PROJECT_DIR' && '$TINYACTOR' build '$dylib_ta' '$dylib_bc'" >"$dylib_out" 2>"$dylib_err"; then
    local dylib_mode scratch needle dylib_rc
    for dylib_mode in missing noload preabi stale abi; do
      scratch=$(mktemp -d "${TMPDIR:-/tmp}/dylib_scratch_$$XXXXXX")
      # scratch install root: the module lookup happens next to THIS tavm
      # copy (host_module_path), so the controlled lib/ below is what the
      # loader sees — never the repo tree.
      cp "$PROJECT_DIR/tavm" "$scratch/tavm" || dylib_ok=0
      chmod +x "$scratch/tavm"
      case "$dylib_mode" in
                missing)
          needle="cannot load C module 'nodyslib'"
          ;;
        noload)
          mkdir -p "$scratch/lib"
          printf 'int placeholder;\n' >"$scratch/stub.c"
          cc -shared -fPIC -o "$scratch/lib/$dylib_mod.$dylib_ext" "$scratch/stub.c" 2>/dev/null \
            || dylib_ok=0
          needle="does not export vm_load_self"
          ;;
        preabi)
          # A module from before ABI versioning: it has the entry point but no
          # ta_abi_version probe. The loader must reject it on the missing
          # probe (h5's sibling), not run it blindly against the new ABI.
          mkdir -p "$scratch/lib"
          printf 'void vm_load_self(void *vm) { (void)vm; }\n' >"$scratch/stub.c"
          cc -shared -fPIC -o "$scratch/lib/$dylib_mod.$dylib_ext" "$scratch/stub.c" 2>/dev/null \
            || dylib_ok=0
          needle="exports no ABI version"
          ;;
        stale)
          # A real module includes ta.h, which is where the ABI probe comes
          # from; including it here keeps this stub on the VM's own ABI so the
          # case still exercises the "entry point ran but function absent"
          # diagnostic rather than tripping an ABI check first.
          mkdir -p "$scratch/lib"
          printf '#include "ta.h"\nvoid vm_load_self(void *vm) { (void)vm; }\n' >"$scratch/stub.c"
          cc -shared -fPIC -I"$PROJECT_DIR" -o "$scratch/lib/$dylib_mod.$dylib_ext" "$scratch/stub.c" 2>/dev/null \
            || dylib_ok=0
          needle="provides no 'nodyslib.thing'"
          ;;
        abi)
          # VM refuses a module built against a different module ABI (issue
          # #264 E3): here the probe reports another version. 0 is never a
          # valid TA_ABI_VERSION (it starts at 1), so it stays wrong even if
          # the constant is later bumped.
          mkdir -p "$scratch/lib"
          printf 'int ta_abi_version(void) { return 0; }\nvoid vm_load_self(void *vm) { (void)vm; }\n' >"$scratch/stub.c"
          cc -shared -fPIC -o "$scratch/lib/$dylib_mod.$dylib_ext" "$scratch/stub.c" 2>/dev/null \
            || dylib_ok=0
          needle="ABI mismatch"
          ;;
      esac
      run_with_timeout 60 bash -c "cd '$scratch' && '$scratch/tavm' -q '$dylib_bc'" >"$dylib_out" 2>"$dylib_err"
      dylib_rc=$?
      if [ "$dylib_rc" -ne 1 ] || ! grep -qF "module 'nodyslib'" "$dylib_err" \
         || ! grep -qF "$needle" "$dylib_err" || [ -s "$dylib_out" ]; then
        dylib_ok=0
        dylib_bad="$dylib_bad $dylib_mode(rc=$dylib_rc:$(head -2 "$dylib_err" | tr '\n' '|'))"
      fi
      rm -rf "$scratch"
    done
    if [ "$dylib_ok" -eq 1 ]; then
      echo -e "${GREEN}✅ PASS${NC}"
      PASSED=$((PASSED + 1))
    else
      echo -e "${RED}❌ FAIL${NC} ($dylib_bad)"
      FAILED=$((FAILED + 1))
      FAILED_TESTS+=("crash dylib-missing (load-failure diagnostic: $dylib_bad)")
    fi
  else
    echo -e "${RED}❌ FAIL${NC} (could not build $dylib_ta)"
    FAILED=$((FAILED + 1))
    FAILED_TESTS+=("crash dylib-missing (build of test .tabc failed)")
  fi
  rm -f "$dylib_bc" "$dylib_out" "$dylib_err"

  # ---------------------------------------------------------------
  # (i) the compiler's OWN dylib (issue #281 -> C3): the driver used to read
  #     the lib prelude text with sexp.parse (bytecode.lib_src), so compiling
  #     ANY program needed lib/sexp.dylib. Since the reader moved into the
  #     compiler layer (lib/bootstrap/kl.ta) the compile path needs no C module
  #     at all — this case asserts that inversion, in both directions:
  #       (i1) sexp absent -> a plain program still compiles (rc=0, artifact
  #            written, no sexp anywhere in stderr). Before C3 this aborted
  #            with "cannot load C module 'sexp'"; if the compile path ever
  #            regains a dylib dependency, this is the regression.
  #       (i2) sexp absent + a program that DOES `import sexp` -> load-time
  #            diagnostic still names the module and the attempted file, and
  #            is NOT an arena abort. Missing dylibs must never be tolerated
  #            silently (that was #281's failure mode).
  #     The loader resolves lib/<mod>.<ext> next to the host executable
  #     only (src/main.c find_cfunc_autoload -> host_module_path), so the
  #     scratch dir gets both: its own copy of tavm as the host, and a lib/
  #     of symlinks with sexp left out as that host's module dir — otherwise
  #     the repo's sexp gets loaded and the case is vacuous. Nothing in the
  #     repo is moved or renamed.
  # ---------------------------------------------------------------
  local c_dir c_ext c_out c_err c_rc c_ok=1 c_bad="" c_base
  case "$(uname)" in Darwin) c_ext=dylib ;; *) c_ext=so ;; esac
  c_base="sexp${MOD_SUFFIX}.$c_ext"
  c_dir=$(mktemp -d "${TMPDIR:-/tmp}/compiler_dylib_$$XXXXXX")
  c_out=$(mktemp "${TMPDIR:-/tmp}/compiler_dylib_$$XXXXXX.out")
  c_err=$(mktemp "${TMPDIR:-/tmp}/compiler_dylib_$$XXXXXX.err")
  mkdir -p "$c_dir/lib"
  for f in "$PROJECT_DIR"/lib/*; do
    [ "$(basename "$f")" = "$c_base" ] && continue
    ln -s "$f" "$c_dir/lib/$(basename "$f")"
    done
  # 宿主可执行文件也要落在 scratch 里（查找只在宿主旁：tavm 拷贝 + 旁边受控
  # 的 lib/ 共同构成 scratch 安装根，见上面注释）
  cp "$PROJECT_DIR/tavm" "$c_dir/tavm" || c_ok=0
  chmod +x "$c_dir/tavm"
  # E2 契约：编译期 stdlib .ta 从发行版 vendor 树解析（docs/modules.md）——
  # scratch 作为一个"用户项目"，预装发行版 vendor 符号链接（仓库即发行版）。
  # loader 的 dylib 查找只在宿主旁，不受此影响：sexp 的 dylib 在宿主
  # （$c_dir/tavm）旁边的 $c_dir/lib 里不存在（上面 $c_base 的排除），所以
  # (i2) 的运行期响亮诊断断言保持有效。
  mkdir -p "$c_dir/vendor"
  ln -s "$PROJECT_DIR" "$c_dir/vendor/tinyactor" || c_ok=0
  printf 'fn main() { print(1) }\n' >"$c_dir/prog.ta"
  printf 'import "tinyactor:lib/sexp"\nfn main() { print(sexp.parse("(a)")) }\n' >"$c_dir/prog-sexp.ta"

  TOTAL=$((TOTAL + 1))
  printf "  %-50s " "compiler-dylib-missing:"

  # run_compiler_dylib_case <src.ta in $c_dir>
  run_compiler_dylib_case() {
    run_with_timeout 60 bash -c "cd '$c_dir' && ./tavm -q '$PROJECT_DIR/lib/bootstrap.tabc' '$1' out.tabc" >"$c_out" 2>"$c_err"
    c_rc=$?
  }

  # (i1) sexp absent: the compile path needs nothing from lib/sexp.<ext>
  rm -f "$c_dir/out.tabc"
  run_compiler_dylib_case prog.ta
  if [ "$c_rc" -ne 0 ] || [ ! -s "$c_dir/out.tabc" ] || grep -qi "sexp" "$c_err"; then
    c_ok=0
    c_bad="compile-needs-no-dylib(rc=$c_rc:$(head -2 "$c_err" | tr '\n' '|'))"
  fi

  # (i2) sexp absent + a program that DOES `import sexp`: the compile half is
  #      still dylib-free (that is itself C3: source may *mention* sexp), but
  #      the produced image must fail LOUDLY when run — module + attempted
  #      file + reason, never an arena abort (#281). Compile and run are
  #      separate assertions because the loader resolves C modules at run
  #      time, which is exactly why the compiler stopped needing them.
  rm -f "$c_dir/out.tabc"
  run_compiler_dylib_case prog-sexp.ta
  if [ "$c_rc" -ne 0 ] || [ ! -s "$c_dir/out.tabc" ]; then
    c_ok=0
    c_bad="$c_bad sexp-user-compile(rc=$c_rc:$(head -2 "$c_err" | tr '\n' '|'))"
  fi
  run_with_timeout 60 bash -c "cd '$c_dir' && ./tavm -q out.tabc" >"$c_out" 2>"$c_err"
  c_rc=$?
  if [ "$c_rc" -ne 1 ] || [ -s "$c_out" ] \
     || ! grep -qF "cannot load C module 'sexp'" "$c_err" \
     || ! grep -qF "lib/$c_base" "$c_err" \
     || grep -qi arena "$c_err"; then
    c_ok=0
    c_bad="$c_bad sexp-user-run(rc=$c_rc:$(head -2 "$c_err" | tr '\n' '|'))"
  fi

  if [ "$c_ok" -eq 1 ]; then
    echo -e "${GREEN}✅ PASS${NC}"
    PASSED=$((PASSED + 1))
  else
    echo -e "${RED}❌ FAIL${NC} ($c_bad)"
    FAILED=$((FAILED + 1))
    FAILED_TESTS+=("crash compiler-dylib-missing (C3 compile path dylib-free: $c_bad)")
  fi
  rm -rf "$c_dir"
  rm -f "$c_out" "$c_err"
}

# Allow direct execution: bash test/run_crash_tests.sh
if [ "${BASH_SOURCE[0]}" = "$0" ]; then
  source "$(dirname "$0")/lib.sh"
  run_crash_tests
  print_summary
  exit $([ $FAILED -eq 0 ])
fi