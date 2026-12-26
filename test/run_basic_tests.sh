#!/bin/bash
# test/run_basic_tests.sh — run the basic language tests
source "$(dirname "$0")/lib.sh"
run_category "Basic" "$SCRIPT_DIR/basic"
# TLS handshake happy path: lib/tls.ta's env-gated scenario 4 has no
# in-TA server, so run_tls_tests.sh supplies one via openssl s_server.
source "$(dirname "$0")/run_tls_tests.sh"
run_tls_tests
# stdin (fd 0) needs a timed pipe writer; run_stdin_tests.sh supplies one.
source "$(dirname "$0")/run_stdin_tests.sh"
source "$(dirname "$0")/run_io_fd_tests.sh"
run_stdin_tests
run_io_fd_tests
TOTAL=$((TOTAL + 1))
if bash "$SCRIPT_DIR/run_detached_process_tests.sh"; then
  PASSED=$((PASSED + 1))
else
  FAILED=$((FAILED + 1))
  FAILED_TESTS+=("detached process after VM exit")
fi
print_summary
exit $([ $FAILED -eq 0 ])