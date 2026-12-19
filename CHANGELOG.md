# Changelog

All notable user-visible changes to TinyActor are documented here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/); trade-offs and rationale live in
`docs/inspect-design.md` §7, not here.

## Unreleased

### Added

- `tinyactor attach <sock>`: a live inspect session over a Unix socket with REPL, one-shot and
  `--json` forms, so a running VM can be queried without stopping it. The server side is a set of
  read-only methods (`proc.list`, `proc.info`, `proc.stack`, `vm.stats`, `heap.stats`,
  `heap.objects`, `oom.last`, `trace.*`, `prof.*`); the client (`tools/inspect_client.ta`) builds
  the `ps`, `where`, `dump`, `mem`, `flame` and `events` commands on them, so diagnosing a live
  actor system no longer depends on ad-hoc logging.
- Actor names are kept in a pid-keyed open-addressing hash that occupies no memory until the first
  name is set. `TA_ABI_VERSION` stays at 12.
- `heap.stats` reads every actor's metadata inside one `procs_lock` critical section, which roughly
  halves the cost of the call on a 1M-actor system and keeps it within its 100 ms budget.
- `events` and `flame` create their `--out` directory on the client; the server only `stat`s an
  existing directory and answers `-32602` when it is missing, so filesystem ownership stays with
  the caller.
- `ps` and `--json ps` are streamed page by page, so client memory stays bounded on large process
  tables instead of assembling the whole result before printing. `rc=0` guarantees that stdout holds
  exactly one JSON document; a failure mid-stream leaves a truncated document and the reason on
  stderr.
- The inspect contract is documented in `docs/inspect-design.md` and `docs/debugging.md`, with a
  runtime suite (`make test-inspect`), a client suite (`make test-inspect-client`) and an opt-in
  1M-actor gate (`make test-1m-inspect`) keeping the documented behaviour checkable.

### Changed

- The deadlock detector reports a deadlock only after a continuous idle window of at least 200 ms
  (no runnable and no waiting actor). Short wakeup handoffs between actors are no longer reported as
  deadlocks on loaded machines.

### Fixed

- A new process is published in the process table only after all of its fields are initialised.
  Previously `proc.info` could observe a process with unset deadlines.
- Active trace writers `fflush` on a time gate of at most 100 ms, flush the first records
  immediately and flush the tail of a burst once the writer catches up. A trace ring is decodable
  while the process is still alive instead of only at rotation or shutdown. Idle writers make no
  flush syscalls; the flush is not an `fsync`, so a power loss can still discard the last ~100 ms
  (trace is best-effort by design).