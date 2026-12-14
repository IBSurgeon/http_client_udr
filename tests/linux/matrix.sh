#!/usr/bin/env bash
# Run the test suite in every supported configuration and print one line for each.
#
#   tests/linux/matrix.sh
#
# Full logs go to build/logs/<name>.log. Needs /opt/fb3, /opt/fb4, /opt/fb5 (see provision.sh).
set -u
SRC=$(cd "$(dirname "$0")/../.." && pwd)
LOGS=$SRC/build/logs
mkdir -p "$LOGS"
failed=0

run() {
    local name=$1
    shift
    env "$@" bash "$SRC/tests/linux/run.sh" "$ROOT" ${ARGS:-} >"$LOGS/$name.log" 2>&1
    local rc=$?
    [ $rc -eq 0 ] || failed=1
    printf '%-12s rc=%d  %s\n' "$name" "$rc" "$(grep -E ' (passed|failed|error)' "$LOGS/$name.log" | tail -1)"
}

ROOT=/opt/fb3 run fb3      HEADERS_FROM=/opt/fb3
ROOT=/opt/fb4 run fb4      HEADERS_FROM=/opt/fb4
ROOT=/opt/fb5 run fb5      HEADERS_FROM=/opt/fb5
# one binary for all versions: new headers on the old server, old headers on the new server
ROOT=/opt/fb3 run fb3-hdr5 HEADERS_FROM=/opt/fb5
ROOT=/opt/fb5 run fb5-hdr3 HEADERS_FROM=/opt/fb3
# memory errors and undefined behaviour; process memory is not a useful number under ASan
ROOT=/opt/fb5 run fb5-asan HEADERS_FROM=/opt/fb5 SANITIZE=1 LEAK_SCALE=0.2 LEAK_LIMIT_KB=100000000
exit $failed
