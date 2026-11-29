#!/usr/bin/env bash
# ha_api_io.sh — FB_HaApiEntity REST e2e: GET state, POST service
# command, POST state write with readout attributes.  Skips (77) when
# tplcc/sim/python are missing.
set -u
cd "$(dirname "$0")/../.."
TPLCC=${TPLCC:-compiler/target/debug/tplcc}
BUILD=${BUILD:-./build}
FAKE=${HA_FAKE:-tests/homeassistant/ha_rest_fake.py}
PORT=${HA_PORT:-11891}
[ -x "$TPLCC" ] || { echo "tplcc missing: $TPLCC" >&2; exit 77; }
[ -x "$BUILD/tether-plc-sim" ] || { echo "tether-plc-sim missing" >&2; exit 77; }
command -v python3 >/dev/null 2>&1 || { echo "python3 missing" >&2; exit 77; }
[ -f "$FAKE" ] || { echo "ha_rest_fake missing" >&2; exit 77; }
pass=0; fail=0
ok()  { echo "PASS $1"; pass=$((pass+1)); }
bad() { echo "FAIL $1"; fail=$((fail+1)); }

WORK=$(mktemp -d)
REQ="$WORK/requests.jsonl"
SRV_LOG="$WORK/ha.log"
trap 'kill $SRV_PID 2>/dev/null; rm -rf "$WORK"' EXIT

python3 "$FAKE" "$PORT" "$REQ" >"$SRV_LOG" 2>&1 &
SRV_PID=$!
sleep 0.7
kill -0 "$SRV_PID" 2>/dev/null || { bad "HA REST fake start"; \
    cat "$SRV_LOG"; echo "== $pass pass, $fail fail"; exit 1; }

"$TPLCC" build --library --name HaApi \
    libraries/homeassistant/ha_api.st -o "$WORK/ha_api.tplc" \
    >/dev/null 2>&1 \
    && ok "HaApi library" \
    || { bad "HaApi library"; echo "== $pass pass, $fail fail"; exit 1; }

"$TPLCC" build tests/homeassistant/ha_api_case.st \
    --lib "$WORK/ha_api.tplc" \
    -o "$WORK/ha_api_case.tplc" >/dev/null 2>&1 \
    && ok "consumer build with --lib" \
    || { bad "consumer build with --lib"; echo "== $pass pass, $fail fail"; exit 1; }

{
    for i in $(seq 0 600); do
        t=$((i * 10000000))
        if [ "$i" -eq 600 ]; then
            echo "step $i time=$t in 0=00 expect 0=07"
        else
            echo "step $i time=$t in 0=00"
        fi
    done
} > "$WORK/ha.steps"

IMG=/tplc_haapi_$$; CTL="$WORK/ha.ctl"
"$BUILD/tether-plc-sim" --image "$IMG" \
    --package "$WORK/ha_api_case.tplc" \
    --steps "$WORK/ha.steps" --plc "$BUILD/tether-plc" \
    --ctl "$CTL" --settle-ms 1500 >"$WORK/sim.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "all matched" "$WORK/sim.log"; then
    ok "sim replay: REST read + command + state write"
else
    bad "sim replay: REST read + command + state write"
    tail -20 "$WORK/sim.log"
fi

if grep -q '"path":"/api/states/sensor.outdoor_temperature"' "$REQ"; then
    ok "GET /api/states/<entity>"
else
    bad "GET /api/states/<entity>"; cat "$REQ"
fi

if grep -q '"path":"/api/services/switch/turn_on"' "$REQ" \
   && grep -q '"entity_id":"switch.circulation_pump"' "$REQ"; then
    ok "POST /api/services/switch/turn_on"
else
    bad "POST /api/services/switch/turn_on"; cat "$REQ"
fi

if grep -q '"path":"/api/states/sensor.tplc_display"' "$REQ" \
   && grep -q '"state":42.0' "$REQ" \
   && grep -q '"state_class":"measurement"' "$REQ" \
   && grep -q '"suggested_display_precision":1' "$REQ"; then
    ok "POST /api/states/<entity> with readout attributes"
else
    bad "POST /api/states/<entity> with readout attributes"; cat "$REQ"
fi

echo "== $pass pass, $fail fail"
[ $fail -eq 0 ]
