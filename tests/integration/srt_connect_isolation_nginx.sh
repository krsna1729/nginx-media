#!/usr/bin/env bash
#
# SRT destinations that never answer the handshake do not stall the healthy
# destination that shares their lane, even if its first state sample is
# transiently BROKEN with no reject reason (issue #49).
#
# An egress lane serves all of its destinations from one thread, so a connect
# that waits for its handshake holds every lane-mate for the whole connect
# timeout, and again on every retry.  This runs the egress pool on one fixed
# sender, so every lane shares that thread, and adds:
#
#   d00-d15  one per lane, towards a UDP port that swallows every datagram:
#            the handshake is never answered and each attempt times out
#   d16      lane 0 too (lanes are slot % 16), towards this instance's own
#            SRT listener as the publisher of live/back
#
# and samples live/back's program frame count while the dead destinations keep
# retrying.  A lane that blocks in connect leaves live/back without frames for
# seconds at a time; a lane that polls the handshake feeds it continuously.

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
source "$ROOT/tests/integration/ingest_test_helpers.sh"
NGINX="${NGINX_BIN:-$ROOT/.build/nginx-install/sbin/nginx}"
RUN="$ROOT/.build/srt-connect-isolation"
BASE=$(( 23000 + ($$ % 40) * 8 ))
HTTP_PORT=$BASE
SRT_PORT=$(( BASE + 1 ))
DEAD_PORT=$(( BASE + 2 ))
API="http://127.0.0.1:$HTTP_PORT/media/api/v1"
LOG="$RUN/logs/error.log"
COUNT=17
WINDOW_MS=8000
MAX_GAP_MS=1000

if [ ! -x "$NGINX" ]; then
    echo "nginx is not built; run: make nginx" >&2
    exit 1
fi

rm -rf "$RUN"
mkdir -p "$RUN/conf" "$RUN/logs"

PUB_PID=""
HOLE_PID=""

cleanup() {
    [ -n "$PUB_PID" ] && kill -KILL "$PUB_PID" 2>/dev/null
    [ -n "$HOLE_PID" ] && kill -TERM "$HOLE_PID" 2>/dev/null
    "$NGINX" -p "$RUN" -c conf/nginx.conf -s stop 2>/dev/null
    return 0
}
trap cleanup EXIT

fail() {
    echo "FAIL: $*" >&2
    tail -20 "$LOG" >&2
    exit 1
}

fixture="$RUN/srt-connect-status.so"
srt_cflags="$(pkg-config --cflags srt)" || fail "could not find libsrt headers"
${CC:-cc} -shared -fPIC -Wall -Wextra -Werror $srt_cflags \
    "$ROOT/tests/integration/srt_connect_status_fixture.c" -ldl -o "$fixture" \
    || fail "could not build the libsrt status fixture"

# bound, never read: datagrams are dropped without an ICMP error, so the
# caller sees a peer that simply never answers
python3 -c '
import signal, socket, sys
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(("127.0.0.1", int(sys.argv[1])))
signal.sigwait({signal.SIGTERM})
' "$DEAD_PORT" &
HOLE_PID=$!

cat > "$RUN/conf/nginx.conf" <<EOF
worker_processes 1;
daemon on;
error_log logs/error.log info;
pid logs/nginx.pid;

events { worker_connections 256; }

media_srt_listen 127.0.0.1:$SRT_PORT;
media_ingest_secret $RUN/ingest.secret;
media_egress_workers srt 1;

http {
    access_log off;
    server {
        listen 127.0.0.1:$HTTP_PORT;
        location /media/api/ { media_api; }
    }
}
EOF

"$NGINX" -p "$RUN" -c conf/nginx.conf -t >/dev/null 2>&1 || fail "config rejected"
LD_PRELOAD="$fixture" "$NGINX" -p "$RUN" -c conf/nginx.conf || fail "nginx did not start"

for _ in $(seq 1 100); do
    grep -q 'srt listener ready' "$LOG" 2>/dev/null && break
    sleep 0.05
done

BACK_KEY="$(media_test_ingest_key "$API" live back loop srt 100)" \
    || fail "live/back source not created"

timeout 120 ffmpeg -hide_banner -loglevel error -re \
    -f lavfi -i "testsrc2=size=320x240:rate=25" -t 60 \
    -c:v libx264 -preset ultrafast -g 25 -pix_fmt yuv420p -f mpegts \
    "$(media_test_srt_publisher_url "$API" 127.0.0.1 "$SRT_PORT" live src enc 100)" \
    >"$RUN/pub.log" 2>&1 &
PUB_PID=$!
for _ in $(seq 1 100); do
    grep -q 'srt source open live/src' "$LOG" && break
    sleep 0.1
done
grep -q 'srt source open live/src' "$LOG" || fail "the publisher never opened live/src"

# in slot order, so d<i> is in lane i % 16
for i in $(seq 0 $(( COUNT - 1 ))); do
    id="$(printf 'd%02d' "$i")"
    if [ "$i" -eq $(( COUNT - 1 )) ]; then
        body="{\"id\":\"$id\",\"type\":\"srt\",\"host\":\"127.0.0.1\",\"port\":$SRT_PORT,\"streamid\":\"$BACK_KEY\"}"
    else
        body="{\"id\":\"$id\",\"type\":\"srt\",\"host\":\"127.0.0.1\",\"port\":$DEAD_PORT,\"streamid\":\"dead-$id\"}"
    fi
    curl -fsS -X POST -H 'Content-Type: application/json' -d "$body" \
        "$API/streams/live/src/destinations" >/dev/null \
        || fail "destination $id not added"
done

for _ in $(seq 1 300); do
    if grep -q 'srt output 16 not connected' "$LOG"; then
        fail "the healthy destination retried instead of completing its first handshake"
    fi
    grep -q 'srt output 16 connected' "$LOG" && break
    sleep 0.1
done
grep -q 'srt output 16 connected' "$LOG" || fail "the healthy destination never connected"
grep -q 'srt status fixture: injected BROKEN/UNKNOWN' "$LOG" \
    || fail "the transient BROKEN state was not injected"

frames() {
    curl -fsS -m 2 "$API/streams/live/back" 2>/dev/null \
        | grep -o '"program_frames":[0-9]*' | head -1 | cut -d: -f2
}

now_ms() { date +%s%3N; }

# the first frames prove the path; the window measures that it stays fed
for _ in $(seq 1 100); do
    [ "$(frames)" -gt 0 ] 2>/dev/null && break
    sleep 0.1
done
[ "$(frames)" -gt 0 ] 2>/dev/null || fail "live/back never received frames from d16"

START="$(now_ms)"
LAST_CHANGE="$START"
LAST="$(frames)"
FIRST="$LAST"
GAP=0
while [ $(( $(now_ms) - START )) -lt "$WINDOW_MS" ]; do
    sleep 0.1
    VALUE="$(frames)"
    NOW="$(now_ms)"
    if [ -n "$VALUE" ] && [ "$VALUE" != "$LAST" ]; then
        LAST="$VALUE"
        LAST_CHANGE="$NOW"
    fi
    [ $(( NOW - LAST_CHANGE )) -gt "$GAP" ] && GAP=$(( NOW - LAST_CHANGE ))
done

FAILED="$(grep -c 'srt output 0 not connected' "$LOG" || true)"
echo "   live/back frames: $FIRST -> $LAST over ${WINDOW_MS} ms, longest gap ${GAP} ms"
echo "   d00 failed attempts so far: $FAILED"

[ "$(( LAST - FIRST ))" -ge 100 ] \
    || fail "live/back carried $(( LAST - FIRST )) frames in ${WINDOW_MS} ms (expected >= 100 at 25 fps)"
[ "$GAP" -le "$MAX_GAP_MS" ] \
    || fail "live/back went ${GAP} ms without a frame: the dead lane-mates stalled d16"
[ "$FAILED" -ge 2 ] \
    || fail "d00 was not failed and retried while it could not connect ($FAILED attempts)"
[ "$(grep -c -E 'srt output 0 handshake failed: (local connect deadline expired|libsrt state=[0-9]+ reject=)' "$LOG" || true)" -ge 2 ] \
    || fail "d00 handshake failures did not report the deadline or libsrt state"

if grep -qE '\[(alert|emerg)\]|signal [0-9]+|AddressSanitizer' "$LOG"; then
    fail "worker reported an alert or crash"
fi

echo "== srt connect isolation ok"
