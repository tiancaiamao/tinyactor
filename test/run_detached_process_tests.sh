#!/bin/bash
# detached launch 不依赖 actor 或 VM 的生命周期。
set -eu
source "$(dirname "$0")/lib.sh"

dir=$(mktemp -d "${TMPDIR:-/tmp}/ta-detached.XXXXXX")
dir=$(cd "$dir" && pwd -P)
trap 'rm -f "$dir/start" "$dir/pending" "$dir/result"; rmdir "$dir"' EXIT

run_case() {
  local expected=$1
  shift
  run_with_timeout "$TEST_TIMEOUT" "$PROJECT_DIR/tinyactor" run \
    "$SCRIPT_DIR/module/helpers/detached-after-exit.ta" "$dir" "$@"
  test ! -e "$dir/result"
  : > "$dir/start"
  for ((i=0; i<100; i++)); do
    if [ -f "$dir/result" ]; then
      actual=$(<"$dir/result")
      if [ "$actual" = "$expected" ]; then
        rm -f "$dir/start" "$dir/result"
        echo "PASS: detached launch after VM exit ${1:-without stdin}"
        return 0
      fi
      echo 'FAIL: unexpected detached result' >&2
      return 1
    fi
    sleep .03
  done
  echo 'FAIL: detached child did not record a result after VM exit' >&2
  return 1
}

run_case "$dir"
run_case ok stdin