#!/usr/bin/env bash
# Build the UDR, start a private Firebird server, run the tests, stop the server.
#
#   tests/linux/run.sh <firebird_root> [pytest arguments]
#
# Example:  tests/linux/run.sh /opt/fb5 -k "not leak"
#
# Environment:
#   HEADERS_FROM      Firebird root whose include/ is used for the build (default: <firebird_root>)
#   SANITIZE=1        build with ASan + UBSan and load the ASan runtime into the server
#   FB_TEST_PASSWORD  SYSDBA password of the private test server (default: masterkey)
#
# Use a dedicated test machine or container (see provision.sh). The script sets the
# SYSDBA password of <firebird_root> and stops any Firebird started from /opt/fb3..5.
set -uo pipefail

FB=${1:?usage: run.sh <firebird_root> [pytest arguments]}
shift
SRC=$(cd "$(dirname "$0")/../.." && pwd)
HDR=${HEADERS_FROM:-$FB}
PW=${FB_TEST_PASSWORD:-masterkey}
TAG=$(basename "$FB")-hdr-$(basename "$HDR")${SANITIZE:+-asan}
BUILD=$SRC/build/linux-$TAG
DB=/tmp/http_udr_test.fdb
ASAN_LOG=/tmp/http_udr_asan

export FIREBIRD=$FB
export LD_LIBRARY_PATH=$FB/lib
export FIREBIRD_LOCK=/tmp/http_udr_lock
ISQL="$FB/bin/isql -q -bail"

stop_server() {
    for root in /opt/fb3 /opt/fb4 /opt/fb5 "$FB"; do
        pkill -f "^$root/bin/fbguard" 2>/dev/null
        pkill -f "^$root/bin/firebird" 2>/dev/null
    done
    for _ in $(seq 1 50); do
        pgrep -x firebird >/dev/null || break
        sleep 0.2
    done
    pkill -9 -x firebird 2>/dev/null
    return 0
}

echo "== build ($TAG) =="
mkdir -p "$BUILD"
cmake -S "$SRC" -B "$BUILD" -DCMAKE_BUILD_TYPE=RelWithDebInfo -DFIREBIRD_DIR="$HDR" \
      ${SANITIZE:+-DHTTP_UDR_SANITIZE=ON} >"$BUILD/configure.log" 2>&1 \
    || { cat "$BUILD/configure.log"; exit 2; }
cmake --build "$BUILD" -j"$(nproc)" 2>&1 | grep -E "error|warning" | sort -u | head -20
LIB=$(find "$BUILD" -name 'libhttp_client_udr.so' | head -1)
[ -n "$LIB" ] || { echo "build failed: library not found"; exit 2; }

echo "== start Firebird from $FB =="
stop_server
mkdir -p "$FIREBIRD_LOCK"
rm -f "$DB" "$ASAN_LOG".* /tmp/http_udr_fbguard.log
cp "$LIB" "$FB/plugins/udr/libhttp_client_udr.so"
grep -q '^RemoteBindAddress' "$FB/firebird.conf" || echo 'RemoteBindAddress = localhost' >> "$FB/firebird.conf"
echo "create or alter user SYSDBA password '$PW';" | $ISQL -user SYSDBA security.db \
    || { echo "cannot set the SYSDBA password"; exit 2; }

if [ -n "${SANITIZE:-}" ]; then
    export ASAN_OPTIONS="detect_leaks=0:log_path=$ASAN_LOG:handle_segv=0:alloc_dealloc_mismatch=0"
    export UBSAN_OPTIONS="print_stacktrace=1:log_path=$ASAN_LOG"
    # The official Firebird binaries have libstdc++ linked statically. ASan needs the shared
    # one loaded at start, or its __cxa_throw interceptor finds no real function.
    PRELOAD="$(readlink -f "$(gcc -print-file-name=libasan.so)") $(readlink -f "$(gcc -print-file-name=libstdc++.so.6)")"
    LD_PRELOAD=$PRELOAD nohup "$FB/bin/fbguard" -forever </dev/null >/tmp/http_udr_fbguard.log 2>&1 &
else
    nohup "$FB/bin/fbguard" -forever </dev/null >/tmp/http_udr_fbguard.log 2>&1 &
fi

ready=""
for _ in $(seq 1 60); do
    if echo "create database 'localhost:$DB' user 'SYSDBA' password '$PW' default character set utf8;" \
        | $ISQL >/dev/null 2>&1; then
        ready=1
        break
    fi
    sleep 0.5
done
[ -n "$ready" ] || { echo "the server did not start"; cat /tmp/http_udr_fbguard.log; stop_server; exit 2; }
$ISQL -user SYSDBA -password "$PW" -i "$SRC/sql/http_client_install.sql" "localhost:$DB" \
    || { echo "install script failed"; stop_server; exit 2; }
$FB/bin/isql -z </dev/null 2>&1 | head -1

echo "== tests =="
cd "$SRC/tests"
FB_TEST_DSN="localhost:$DB" FB_TEST_USER=SYSDBA FB_TEST_PASSWORD="$PW" \
FB_CLIENT_LIBRARY="$FB/lib/libfbclient.so" \
    timeout "${TEST_TIMEOUT:-2400}" python3 -m pytest -p no:cacheprovider "$@"
rc=$?

stop_server
if ls "$ASAN_LOG".* >/dev/null 2>&1; then
    echo "== sanitizer reports =="
    cat "$ASAN_LOG".* | head -120
    rc=1
fi
exit $rc
