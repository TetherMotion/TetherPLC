#!/usr/bin/env bash
# monolith/uaad_inprocess.sh — positive proof that OPC UA client
# traffic in a MONOLITHIC executable flows through the in-process
# uaad engine: connect/session/read/write/read-back/disconnect against
# the tether_io_motion_server --opcua endpoint, expecting mask 0x7f —
# with no tplc-uaad child of the monolith.
set -u
cd "$(dirname "$0")/../.."

TPLCC=${TPLCC:-./compiler/target/debug/tplcc}
BUILD=${BUILD:-./build}
TETHER_DIR=${TETHER_DIR:-Tether}
SRV=${MOTION_SERVER:-$TETHER_DIR/build/bin/tether_io_motion_server}
PORT=20617; UAPORT=14199
pass=0; fail=0
ok()  { echo "PASS $1"; pass=$((pass+1)); }
bad() { echo "FAIL $1"; fail=$((fail+1)); }

W=$(mktemp -d)
IMG=/tplc_mono_ua_$$
PLC= SRVPID=
cleanup() {
    [ -n "$PLC" ] && kill "$PLC" 2>/dev/null
    [ -n "$SRVPID" ] && kill "$SRVPID" 2>/dev/null
    rm -f /dev/shm/tplc_mono_ua_$$
    rm -rf "$W"
}
trap cleanup EXIT

[ -x "$TPLCC" ] && [ -x "$BUILD/tplc-image" ] && [ -x "$SRV" ] \
    || { echo "SKIP: no tplcc/build tree/motion server"; exit 77; }
[ -f build/runtime-core/manifest.json ] \
    || { echo "SKIP: no runtime-core manifest"; exit 77; }

"$SRV" --bind 127.0.0.1 --port "$PORT" --axes 4 --clock sim \
    --opcua "$UAPORT" >"$W/server.log" 2>&1 &
SRVPID=$!
sleep 0.5
kill -0 "$SRVPID" 2>/dev/null || { echo "SKIP: motion server failed"; exit 77; }
grep -q "opc ua" "$W/server.log" || { echo "SKIP: no open62541 in server"; exit 77; }

"$TPLCC" build --library --name Tc2_OPCUA \
    compat/tc2/tc2_opcua.st -o "$W/tc2_opcua.tplc" >/dev/null 2>&1 \
    && ok "Tc2_OPCUA library" || { bad "Tc2_OPCUA library"; echo "== $pass pass, $fail fail"; exit 1; }

"$TPLCC" build tests/compat/tc2_opcua_case.st \
    --lib "$W/tc2_opcua.tplc" --monolith \
    -o "$W/ua.tplx" >"$W/build.log" 2>&1 \
    && ok "monolith build" \
    || { bad "monolith build"; tail -5 "$W/build.log"; echo "== $pass pass, $fail fail"; exit 1; }

"$BUILD/tplc-image" create "$IMG" 64 64 >/dev/null 2>&1
"$W/ua.tplx" --image "$IMG" --packages "$W/pkg" --ctl "$W/plc.ctl" \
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
    ok "opc ua connect/read/write/readback/disconnect complete through the uaad ABI"
else
    bad "mask never reached 0x7f (got '${final:-?}')"
    tail -5 "$W/plc.log"
fi

if pgrep -P "$PLC" -x tplc-uaad >/dev/null 2>&1; then
    bad "tplc-uaad helper is a child of the monolith — in-process path not proven"
else
    ok "no tplc-uaad child of the monolith — traffic was in-process"
fi

echo "== $pass pass, $fail fail"
[ "$fail" -eq 0 ]
