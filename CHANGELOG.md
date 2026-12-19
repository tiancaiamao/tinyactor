# Changelog

## Unreleased

### Inspect toolchain

- Added a live inspect session over a Unix socket: `tinyactor attach <sock>` exposes REPL,
  one-shot, and `--json` forms so a running VM can be queried without stopping it.
- Added inspect methods (`proc.list`, `proc.info`, `proc.stack`, `vm.stats`, `heap.stats`,
  `heap.objects`, `oom.last`, `trace.*`, `prof.*`) and the `attach` commands built on them
  (`ps`, `where`, `dump`, `mem`, `flame`, `events`), so diagnosing a live actor system no longer
  depends on ad-hoc logging. Actor names are stored in a pid-keyed open-addressing table
  that occupies zero bytes until first use; `TA_ABI_VERSION` stays at 12.
- Added `heap.stats` as a single critical-section read of process metadata, reducing the 1M-actor
  median from 69 ms to 38.7 ms and keeping the query within its 100 ms budget.
- Added client-side directory creation for `events` and `flame`; the server only validates an
  existing directory and rejects missing ones with `-32602`, so filesystem ownership stays with
  the caller.
- Added periodic `fflush` (at most 100 ms apart) to active trace writers, with immediate flush of
  the first records and of the final records once the writer catches up, so a ring file is
  decodable while the process is still alive without waiting for more events. Idle writers make no
  flush syscalls. Power loss can still discard the last ~100 ms; trace is best-effort by design.
- Added streamed, paged `ps` output and a streamed `--json ps` envelope, keeping client memory
  bounded on large process tables instead of assembling the whole result before printing.
- Changed the deadlock detector to require a continuous idle window of at least 200 ms (no
  runnable and no waiting actor), so short wakeup handoffs no longer produce false deadlocks.
- Documented the inspect contract in `docs/inspect-design.md` and `docs/debugging.md`, and added
  focused runtime/client tests plus an opt-in 1M-actor gate, so the documented behavior stays
  checkable against the implementation.
