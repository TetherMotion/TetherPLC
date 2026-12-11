#!/usr/bin/env bash
# monolith/sockd_inprocess.sh — positive proof that generic TCP socket
# traffic in a MONOLITHIC executable flows through the in-process
# sockd engine: the tc2_tcpip loopback sequence (listen/connect/accept/
# send/receive/close) expecting mask 0x7f — with no tplc-sockd child.
set -u
cd "$(dirname "$0")/../.."

TPLCC=${TPLCC:-./compiler/target/debug/tplcc}
BUILD=${BUILD:-./build}
pass=0; fail=0
ok()  { echo "PASS $1"; pass=$((pass+1)); }
bad() { echo "FAIL $1"; fail=$((fail+1)); }

W=$(mktemp -d)
IMG=/tplc_mono_sock_$$
PLC=
cleanup() {
    [ -n "$PLC" ] && kill "$PLC" 2>/dev/null
    rm -f /dev/shm/tplc_mono_sock_$$
    rm -rf "$W"
}
trap cleanup EXIT

[ -x "$TPLCC" ] && [ -x "$BUILD/tplc-image" ] \
    || { echo "SKIP: no tplcc/build tree"; exit 77; }
[ -f build/runtime-core/manifest.json ] \
    || { echo "SKIP: no runtime-core manifest"; exit 77; }

"$TPLCC" build --library --name Tc2_TcpIp \
    compat/tc2/tc2_tcpip.st -o "$W/tc2_tcpip.tplc" >/dev/null 2>&1 \
    && ok "Tc2_TcpIp library" || { bad "Tc2_TcpIp library"; echo "== $pass pass, $fail fail"; exit 1; }

"$TPLCC" build tests/compat/tc2_tcpip_case.st \
    --lib "$W/tc2_tcpip.tplc" --monolith \
    -o "$W/sock.tplx" >"$W/build.log" 2>&1 \
    && ok "monolith build" \
    || { bad "monolith build"; tail -5 "$W/build.log"; echo "== $pass pass, $fail fail"; exit 1; }

"$BUILD/tplc-image" create "$IMG" 64 64 >/dev/null 2>&1
"$W/sock.tplx" --image "$IMG" --packages "$W/pkg" --ctl "$W/plc.ctl" \
    >"$W/plc.log" 2>&1 &
PLC=$!
sleep 1
kill -0 "$PLC" 2>/dev/null || { bad "monolith died at startup"; tail -10 "$W/plc.log"; echo "== $pass pass, $fail fail"; exit 1; }
ok "monolith running"

qword0() {
    "$BUILD/tplc-image" dump "$IMG" --out 4 2>/dev/null \
        | awk '/^--- %Q/{f=1;next} f&&/^  000000/{print $2; exit}'
}
final=""
for i in $(seq 1 300); do
    final=$(qword0)
    [ "$final" = "7f" ] && break
    kill -0 "$PLC" 2>/dev/null || break
    sleep 0.1
done

if [ "$final" = "7f" ]; then
    ok "socket listen/connect/accept/send/receive/close complete through the sockd ABI"
else
    bad "mask never reached 0x7f (got '${final:-?}')"
    tail -5 "$W/plc.log"
fi

if pgrep -P "$PLC" -x tplc-sockd >/dev/null 2>&1; then
    bad "tplc-sockd helper is a child of the monolith — in-process path not proven"
else
    ok "no tplc-sockd child of the monolith — traffic was in-process"
fi

echo "== $pass pass, $fail fail"
[ "$fail" -eq 0 ]
