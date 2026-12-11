#!/usr/bin/env bash
# monolith/modbus_inprocess.sh — positive proof that Modbus TCP client
# traffic in a MONOLITHIC executable flows through the in-process
# modbusd engine: the full tc2_modbussrv sequence against the python
# test server, expecting mask 0x3f in %QD0 — with no tplc-modbusd
# process anywhere.
set -u
cd "$(dirname "$0")/../.."

TPLCC=${TPLCC:-./compiler/target/debug/tplcc}
BUILD=${BUILD:-./build}
pass=0; fail=0
ok()  { echo "PASS $1"; pass=$((pass+1)); }
bad() { echo "FAIL $1"; fail=$((fail+1)); }

WORK=$(mktemp -d)
IMG=/tplc_mono_mb_$$
CTL=$WORK/mb.ctl
SRV_PID= PLC=
cleanup() {
    [ -n "$PLC" ] && kill "$PLC" 2>/dev/null
    [ -n "$SRV_PID" ] && kill "$SRV_PID" 2>/dev/null
    rm -f /dev/shm/tplc_mono_mb_$$
    rm -rf "$WORK"
}
trap cleanup EXIT

[ -x "$TPLCC" ] && [ -x "$BUILD/tplc-image" ] && command -v python3 >/dev/null \
    || { echo "SKIP: no tplcc/build tree/python3"; exit 77; }
[ -f build/runtime-core/manifest.json ] \
    || { echo "SKIP: no runtime-core manifest"; exit 77; }

python3 tests/compat/modbus_test_server.py 15088 >"$WORK/mb_srv.log" 2>&1 &
SRV_PID=$!
sleep 0.3
kill -0 $SRV_PID 2>/dev/null || { echo "SKIP: modbus test server failed"; exit 77; }

"$TPLCC" build --library --name Tc2_ModbusSrv \
    compat/tc2/tc2_modbussrv.st -o "$WORK/tc2_modbussrv.tplc" >/dev/null 2>&1 \
    && ok "Tc2_ModbusSrv library" || { bad "Tc2_ModbusSrv library"; echo "== $pass pass, $fail fail"; exit 1; }

"$TPLCC" build tests/compat/tc2_modbussrv_case.st \
    --lib "$WORK/tc2_modbussrv.tplc" --monolith \
    -o "$WORK/mb.tplx" >"$WORK/build.log" 2>&1 \
    && ok "monolith build" \
    || { bad "monolith build"; tail -5 "$WORK/build.log";
         echo "== $pass pass, $fail fail"; exit 1; }

"$BUILD/tplc-image" create "$IMG" 64 64 >/dev/null 2>&1
"$WORK/mb.tplx" --image "$IMG" --packages "$WORK/pkg" --ctl "$CTL" \
    >"$WORK/plc.log" 2>&1 &
PLC=$!
sleep 1
kill -0 "$PLC" 2>/dev/null || { bad "monolith died at startup"; tail -10 "$WORK/plc.log"; echo "== $pass pass, $fail fail"; exit 1; }
ok "monolith running"

qword0() {
    "$BUILD/tplc-image" dump "$IMG" --out 4 2>/dev/null \
        | awk '/^--- %Q/{f=1;next} f&&/^  000000/{print $2; exit}'
}
final=""
for i in $(seq 1 400); do
    final=$(qword0)
    [ "$final" = "3f" ] && break
    kill -0 "$PLC" 2>/dev/null || break
    sleep 0.1
done

if [ "$final" = "3f" ]; then
    ok "modbus read/write/coils/exception sequence complete through the modbusd ABI"
else
    bad "mask never reached 0x3f (got '${final:-?}')"
    tail -5 "$WORK/plc.log"
fi

# positive path proof: the monolith must not have a helper child.
# (a global pgrep would false-positive on legitimate helpers of
# concurrent dynamic-mode tests — only our own process tree matters)
if pgrep -P "$PLC" -x tplc-modbusd >/dev/null 2>&1; then
    bad "tplc-modbusd helper is a child of the monolith — in-process path not proven"
else
    ok "no tplc-modbusd child of the monolith — traffic was in-process"
fi

echo "== $pass pass, $fail fail"
[ "$fail" -eq 0 ]
