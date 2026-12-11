#!/usr/bin/env bash
# monolith/mqtt_inprocess.sh — positive proof that MQTT client traffic
# in a MONOLITHIC executable flows through the in-process mqttd engine:
# plain tcp loopback against the python fake broker, expecting the
# link/sub/tx/rx mask 0x1f in %QD0 — with no tplc-mqttd process anywhere.
set -u
cd "$(dirname "$0")/../.."

TPLCC=${TPLCC:-./compiler/target/debug/tplcc}
BUILD=${BUILD:-./build}
FAKE=${MQTT_FAKE:-tests/compat/mqtt_broker_fake.py}
PORT=11883
pass=0; fail=0
ok()  { echo "PASS $1"; pass=$((pass+1)); }
bad() { echo "FAIL $1"; fail=$((fail+1)); }

WORK=$(mktemp -d)
IMG=/tplc_mono_mqtt_$$
CTL=$WORK/mqtt.ctl
SRV_PID= PLC=
cleanup() {
    [ -n "$PLC" ] && kill "$PLC" 2>/dev/null
    [ -n "$SRV_PID" ] && kill "$SRV_PID" 2>/dev/null
    rm -f /dev/shm/tplc_mono_mqtt_$$
    rm -rf "$WORK"
}
trap cleanup EXIT

[ -x "$TPLCC" ] && [ -x "$BUILD/tplc-image" ] && command -v python3 >/dev/null \
    || { echo "SKIP: no tplcc/build tree/python3"; exit 77; }
[ -f "$FAKE" ] || { echo "SKIP: no fake broker"; exit 77; }
[ -f build/runtime-core/manifest.json ] \
    || { echo "SKIP: no runtime-core manifest"; exit 77; }

python3 "$FAKE" "$PORT" >"$WORK/broker.log" 2>&1 &
SRV_PID=$!
sleep 0.7
kill -0 "$SRV_PID" 2>/dev/null || { echo "SKIP: broker start failed"; exit 77; }

"$TPLCC" build --library --name MqttBlocks \
    libraries/mqtt/mqtt_blocks.st -o "$WORK/mqtt_blocks.tplc" \
    >/dev/null 2>&1 \
    && ok "MqttBlocks library" \
    || { bad "MqttBlocks library"; echo "== $pass pass, $fail fail"; exit 1; }

"$TPLCC" build tests/monolith/mqtt_tcp_case.st \
    --lib "$WORK/mqtt_blocks.tplc" --monolith \
    -o "$WORK/mqtt.tplx" >"$WORK/build.log" 2>&1 \
    && ok "monolith build" \
    || { bad "monolith build"; tail -5 "$WORK/build.log";
         echo "== $pass pass, $fail fail"; exit 1; }

"$BUILD/tplc-image" create "$IMG" 64 64 >/dev/null 2>&1
"$WORK/mqtt.tplx" --image "$IMG" --packages "$WORK/pkg" --ctl "$CTL" \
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
for i in $(seq 1 300); do
    final=$(qword0)
    [ "$final" = "1f" ] && break
    kill -0 "$PLC" 2>/dev/null || break
    sleep 0.1
done

if [ "$final" = "1f" ]; then
    ok "mqtt link/sub/tx/rx loopback complete through the mqttd ABI"
elif [ "$final" = "ad" ] || [ "$final" = "dead" ]; then
    bad "mask 0xDEAD — link/tx/rx error inside the case"
    tail -5 "$WORK/plc.log"
else
    bad "mask never reached 0x1f (got '${final:-?}')"
    tail -5 "$WORK/plc.log"
fi

# positive path proof: the monolith must not have a helper child.
# (a global pgrep would false-positive on legitimate helpers of
# concurrent dynamic-mode tests — only our own process tree matters)
if pgrep -P "$PLC" -x tplc-mqttd >/dev/null 2>&1; then
    bad "tplc-mqttd helper is a child of the monolith — in-process path not proven"
else
    ok "no tplc-mqttd child of the monolith — traffic was in-process"
fi

echo "== $pass pass, $fail fail"
[ "$fail" -eq 0 ]
