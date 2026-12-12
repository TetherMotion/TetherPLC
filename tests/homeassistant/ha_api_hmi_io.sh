#!/usr/bin/env bash
# ha_api_hmi_io.sh — FB_HaApiEntity REST e2e for control kinds 8-11:
# select/light/cover/climate service calls carry their data fragment
# (option/brightness_pct/position/temperature) and climate readback
# surfaces attributes.temperature as OutValue2.  Skips (77) when
# tplcc/sim/python are missing.
set -u
cd "$(dirname "$0")/../.."
TPLCC=${TPLCC:-compiler/target/debug/tplcc}
BUILD=${BUILD:-./build}
FAKE=${HA_FAKE:-tests/homeassistant/ha_rest_fake.py}
PORT=${HA_PORT:-11892}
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

"$TPLCC" build tests/homeassistant/ha_api_hmi_case.st \
    --lib "$WORK/ha_api.tplc" \
    -o "$WORK/ha_api_hmi_case.tplc" >/dev/null 2>&1 \
    && ok "consumer build with --lib" \
    || { bad "consumer build with --lib"; echo "== $pass pass, $fail fail"; exit 1; }

{
    for i in $(seq 0 600); do
        t=$((i * 10000000))
        if [ "$i" -eq 600 ]; then
            echo "step $i time=$t in 0=00 expect 0=3f"
        else
            echo "step $i time=$t in 0=00"
        fi
    done
} > "$WORK/ha.steps"

IMG=/tplc_haapihmi_$$; CTL="$WORK/ha.ctl"
"$BUILD/tether-plc-sim" --image "$IMG" \
    --package "$WORK/ha_api_hmi_case.tplc" \
    --steps "$WORK/ha.steps" --plc "$BUILD/tether-plc" \
    --ctl "$CTL" --settle-ms 1500 >"$WORK/sim.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "all matched" "$WORK/sim.log"; then
    ok "sim replay: kinds 8-11 service calls + climate readback"
else
    bad "sim replay: kinds 8-11 service calls + climate readback"
    tail -20 "$WORK/sim.log"
fi

# ---- service-call bodies logged by the fake ----
line() { grep -F "$1" "$REQ"; }

if line '"path":"/api/services/select/select"' | grep -q '"option":"auto"'; then
    ok "select/select carries option"
else
    bad "select/select carries option"; cat "$REQ"
fi

if line '"path":"/api/services/light/turn_on"' | grep -q '"brightness_pct":60'; then
    ok "light/turn_on carries brightness_pct"
else
    bad "light/turn_on carries brightness_pct"; cat "$REQ"
fi

if line '"path":"/api/services/light/turn_off"' | grep -q '"entity_id":"light.kitchen"' \
   && ! line '"path":"/api/services/light/turn_off"' | grep -q 'brightness_pct'; then
    ok "light/turn_off is bare entity_id"
else
    bad "light/turn_off is bare entity_id"; cat "$REQ"
fi

if line '"path":"/api/services/cover/set_cover_position"' | grep -q '"position":45'; then
    ok "cover/set_cover_position carries position"
else
    bad "cover/set_cover_position carries position"; cat "$REQ"
fi

if line '"path":"/api/services/climate/set_temperature"' | grep -q '"temperature":21.5'; then
    ok "climate/set_temperature carries temperature"
else
    bad "climate/set_temperature carries temperature"; cat "$REQ"
fi

if grep -q '"path":"/api/states/climate.thermostat"' "$REQ"; then
    ok "GET /api/states/climate.thermostat (OutValue2 readback)"
else
    bad "GET /api/states/climate.thermostat (OutValue2 readback)"; cat "$REQ"
fi

echo "== $pass pass, $fail fail"
[ $fail -eq 0 ]
