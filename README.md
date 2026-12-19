# TinyActor

A lightweight Actor language + VM. Functional and type-safe, with Erlang-style actor concurrency running on a self-hosted compiler and a lightweight bytecode VM. Embeddable in C.

## The language in one screen

```ta
// An ADT defines the two shapes a message can take; match destructures them
type Msg { Add(a, b); Mul(a, b) }

fn worker() {
  match recv() {
    Add(a, b) -> print(a + b)   // Add(20, 22) received → 42
    Mul(a, b) -> print(a * b)
  }
}

fn main() {
  let pid = spawn(fn { worker() })  // concurrency: start an actor
  send(pid, Add(20, 22))            // communication: messages are ADT values
}
```

```console
$ ./tinyactor run hello.ta
42
```

## Features

- **Actor concurrency as a first-class citizen** — `spawn` / `send` / `recv` are syntax, not a library. Each actor has its own GC: no global stop-the-world.
- **Type safety** — Hindley-Milner type inference + generic ADTs + exhaustive pattern matching. Errors are caught at compile time.
- **Self-hosted compiler** — the whole pipeline (tokenizer / parser / typecheck / lower-ast / compile) is written in TA itself. `make test-bootstrap` verifies the fixed point: the compiler rebuild must be byte-identical to the committed `bootstrap.tabc`.
- **C interop** — TA is the protagonist, C is the glue: C modules are dynamically loaded via `import` (`lib/demo.c` template — see [docs/c-module.md](docs/c-module.md), including the load-failure diagnostics table).

- **Builtin modules** — `net` / `http` / `bufio` / `result` / `option` / `list` / `str` / `math`.
- **Lightweight** — the C VM is only a few thousand lines (VM / scheduler / per-process GC / NaN-boxed values). Full design in [docs/design.md](docs/design.md).
- **Observability** — sampling profiler (`tavm --profile[=base]`: speedscope json + folded stacks at run end) and a unified event sink (`trace.set_sink`, see [docs/trace-design.md](docs/trace-design.md)). With `--profile` + `TA_PROF=1`, a running image can dump live TA-level flame graphs mid-run via `vm.prof_dump(path)` — no restart needed.
- **Live inspection** — a running image serves the inspect protocol on a Unix socket (`inspect.serve_unix(path)`, [docs/inspect-design.md](docs/inspect-design.md)), and `tinyactor attach <socket>` asks it things: `ps` / `where PID` / `dump` / `mem` / `oom` / `vm` / `flame cpu|alloc` / `events`, as a REPL, one-shot, or `--json`. How-to in [docs/debugging.md](docs/debugging.md) §4.

## Quick start

```console
$ make                    # build tavm (the C VM) + C modules
$ ./tinyactor run hello.ta
42
```

`tinyactor` is the command-line entry point:

```
usage: tinyactor <command> [args...]

    build <src>.ta [out]          Compile only; write bytecode image to <out>
                                (default: <src dir>/<base>.tabc)
  build <src>.ta --emit-kl [out.kl]
                                Compile and write a .kl text dump instead
                                (default: <src dir>/<base>.kl)
  build <src>.kl <out>          Compile .kl text back to a bytecode image
  run   <src>.ta [args...]      Compile and run (build to /tmp, then tavm)
  run   <src>.tabc [args...]    Run a prebuilt bytecode image as-is (no
                                compile; equivalent to `tavm -q <img> args`)
  fmt   <file>.ta               Format .ta in place (token-level, gofmt-style)
  fmt   --check <file>.ta       Check formatting; exits 1 if file differs
  help                          Show this help
```

Zero-install tinkering in the browser: [Playground](docs/playground.html) (WASM build — see `scripts/build-wasm.sh`).

## Using tinyactor from another project

The distribution unit is the **installation root**, not a single binary:
`tinyactor` (script) finds `tavm` next to itself, module dylibs are found next
to the host executable, and compilation is seeded by `lib/bootstrap.tabc` —
they only work as one tree. Never copy `tavm` alone.

```console
$ git clone <tinyactor-url> && cd tinyactor && git checkout <ref>   # pin
$ make && make install PREFIX=$HOME/tools/ta   # full tree at PREFIX, same layout
$ $HOME/tools/ta/tinyactor --version           # tavm <commit> (TA_ABI_VERSION n, TA_BC_VERSION n)
```

To pin the toolchain the same way you pin libraries, list it in your
`tinyactor.deps` as `tinyactor git+<url> <ref>` and run `tinyactor vendor` —
the resolved commit is written to `tinyactor.lock` (committed to git, so every
machine vendors the identical toolchain); then `make -C vendor/tinyactor`.
Upgrade with `tinyactor vendor --update tinyactor` (see docs/modules.md §10).

## Project layout

| Path | Contents |
|------|----------|
| `src/` | The C VM: `vm.c` (bytecode execution), `scheduler.c` (scheduler / processes / mailboxes), `gc.c` (per-process semispace GC), `val.c` (NaN-boxing), `net.c` (network builtins) |
| `lib/` | TA compiler sources in `lib/bootstrap/` (`tokenizer.ta` / `parser.ta` / `typecheck.ta` / `compile.ta` / `lower-ast.ta` / `kl.ta` / `modsig.ta` / `bytecode.ta` / `fmt.ta` / `driver.ta`) + standard library + the C modules `demo.c` (template) / `inspect.c` (live inspection, `tinyactor attach`'s server side) + the build artifact `bootstrap.tabc` |
| `vendor/` | Dependency trees — **generated, not committed**. `import "<tree>:<path>"` resolves mechanically to `vendor/<tree>/<path>.ta` (root = first ancestor of the entry file holding `vendor/`). `tinyactor.deps` is the only file in git: one line per tree (`[local] <tree> <source> [ref]`, where source is a local directory, `.` for the project itself, `git+<url>` for a clone, or a bare `host/path` tree name that means `git+https://host/path`), and `tinyactor vendor` materialises `vendor/` from it. Because resolution sees exactly one root, `vendor` also merges the deps files of the trees it pulls in (A→B→C needs only B listed, or C is `module not found`); a line prefixed `local` is this repo's own build-only tree and is not propagated, and one tree name pinned to two different sources is an error (top-level wins with a note). Resolved commits are pinned in `tinyactor.lock` (committed; one line per git tree: `tree \t url \t ref \t sha`), so `vendor/` is reproducible: an upstream branch moving is not followed — `tinyactor vendor --update [tree]` is the explicit way to re-resolve — see [docs/modules.md](docs/modules.md) §10, §12 |
| `test/` | 11 test suites (basic / gc / actor / module / compiler / example / cli / unit-gate / kl-link / kl-sem / fmt-guard) |
| `tools/` | Developer tools run through the CLI: `inspect_client.ta` (the `tinyactor attach` client), `trace_decode` (trace ring files → jsonl / Perfetto), `coverage_html.ta` + `coverage_ta.py` (coverage reports) |
| `example/scripts/` | Runnable examples (echo server, KV server, http server, ...) |
| `docs/` | Design docs, language spec, Playground |
| `scripts/` | WASM build (`build-wasm.sh`) |
| `benchmark/` | Performance benchmarks |

## Build & test

| Command | What it does |
|---------|--------------|
| `make` | Build `tavm` + C modules |
| `make test` | Run all 11 test suites (basic / gc / actor / module / compiler / example / cli / unit-gate / kl-link / kl-sem / fmt-guard) |
| `make bootstrap` | Recompile the TA compiler with `lib/bootstrap.tabc`, writing the artifact back to `lib/bootstrap.tabc` |
| `make test-bootstrap` | Verify the self-hosting fixed point: the rebuild must be byte-identical to `bootstrap.tabc` |
| `make test-gc-asan` / `make test-gc-tsan` | GC tests under AddressSanitizer / ThreadSanitizer (also buildable with `ASAN=1` / `TSAN=1`) |
| `make fmt` / `make fmt-check` | Format C/C++ and `lib/*.ta` + `lib/bootstrap/*.ta` / verify formatting (requires clang-format 18.x — CI pins brew `llvm@18`; a different major fails the version guard before formatting, issue #263) |
| `make benchmark` | Run performance benchmarks |

## Examples

The scripts in `example/scripts/` run directly:

```console
$ ./tinyactor run example/scripts/echo_server.ta    # TCP echo server
$ ./tinyactor run example/scripts/kv_server.ta      # simple KV server
```

`lib/serve.ta` is a static-file HTTP server (built on the `net` module, with one actor per connection):

```console
$ ./tinyactor run lib/serve.ta 8080 /path/to/www
```

## Documentation

- [Design overview](docs/design.md)
- [TA language spec](docs/ta-language-spec.md)
- [Module resolution (`import`)](docs/modules.md)
- [Layered type model](docs/layered-type-model.md)
- [Generic ADT design](docs/generic-adt-design.md)
- [Design decisions](docs/design-decisions.md)
- [Writing C modules](docs/c-module.md)
- [Debugging & observability — what works today](docs/debugging.md)
- [Live inspection (`tinyactor attach`) — design](docs/inspect-design.md)
- [Improvement plan](docs/improvement-plan.md)
- [Typecheck performance analysis](docs/typecheck-performance.md)

## Roadmap

supervisor → hot code reload → persistence → distribution (P0–P3), then performance (P5) and DX (P6). Full plan in [docs/roadmap.md](docs/roadmap.md).

## FAQ (highlights)

**How is this different from Erlang / Go / Lua?**
Erlang is the actor model — TinyActor is a minimal Erlang (a few thousand lines of C VM) but leans harder into type safety at the language level. Go implements CSP; TinyActor implements actors. Like Lua it sits on top of C, but where Lua is designed to be embedded in C, TinyActor calls into C.

**Aren't languages with GC bad?**
GC dramatically lowers the mental burden of writing code. TinyActor takes the per-process route: no global stop-the-world, an actor's GC pause only affects that actor, and with preemptive fair scheduling the whole system can achieve good soft real-time behavior.

**Why not just use Lisp / Python syntax?**
TA's primary user is AI — and AI dislikes heavy parenthesis matching as much as it dislikes indentation as syntax.

The full FAQ lives on the homepage ([中文](docs/index.md) / [English](docs/index-en.md)).

## Project status

- Self-hosting fixed point verified (`make bootstrap` twice → byte-identical `lib/bootstrap.tabc`)
- All 11 test suites pass, 0 failures
- Roadmap in progress — see [docs/roadmap.md](docs/roadmap.md)