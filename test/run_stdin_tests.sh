#!/bin/bash
# test/run_stdin_tests.sh — timed-pipe driver for the non-blocking fd 0 API.
#
# Sourced by test/run_basic_tests.sh after run_category (TLS convention), so
# the shared PASSED/FAILED counters stay in one process. The TA program lives
# in test/fixtures/ because run_category would otherwise run it with no input
# and it needs a writer that closes the pipe.
#
# The writer sends a JSON-RPC line after 0.6s, then keeps the pipe open 0.3s
# before closing. While fd 0 has no data the TA program's heartbeat actor
# must keep making progress: a blocking read(0, ...) would stall the VM's
# only OS thread, and no HEARTBEAT could be printed before REQUEST.
run_stdin_tests() {
  local prog="$SCRIPT_DIR/fixtures/stdin-fd0.ta"
  local log
  log=$(mktemp "${TMPDIR:-/tmp}/stdin_fd0_$$XXXXXX.log")

  TOTAL=$((TOTAL + 1))
  printf "  %-50s " "stdin-fd0 (pipe / actors / EOF):"

      # Wait for the TA program's READY marker rather than guessing how long the
  # compile half takes on a loaded runner; only then start the 0.6s silence
  # window (heartbeats during it prove the reader did not block the thread).
  (
    for _ in $(seq 1 300); do
      grep -qF 'READY' "$log" && break
      sleep 0.1
    done
    sleep 0.6
    printf '%s\n' '{"jsonrpc":"2.0","id":1,"method":"initialize"}'
    sleep 0.3
    ) | run_with_timeout 60 "$TINYACTOR" run "$prog" >"$log" 2>&1
  local status=$?

  # Heartbeats emitted strictly before the request is read (i.e. while the
  # reader actor was suspended). 5 is far below the ~30 expected in 0.6s.
  local early
  early=$(awk '/^REQUEST /{exit} /^HEARTBEAT$/{n++} END{print n+0}' "$log")

  if [ "$status" -eq 0 ] && grep -qF 'PASS' "$log" && [ "$early" -ge 5 ]; then
    echo -e "${GREEN}✅ PASS${NC} (read, ${early} heartbeats before data, EOF)"
    PASSED=$((PASSED + 1))
  else
    echo -e "${RED}❌ FAIL${NC} (exit $status, early heartbeats $early; log: $(head -8 "$log" | tr '\n' '|' | cut -c1-400))"
    FAILED=$((FAILED + 1))
    FAILED_TESTS+=("stdin-fd0 (exit $status, early heartbeats $early)")
  fi
  rm -f "$log"
}