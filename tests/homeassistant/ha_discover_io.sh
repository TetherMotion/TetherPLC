#!/usr/bin/env bash
# ha_discover_io.sh — `tplc ha discover|add` e2e against a fake HA
# REST API.  Skips (77) when the tplc binary or python3 is missing.
set -u
cd "$(dirname "$0")/../.."
TPLC=${TPLC:-compiler/target/debug/tplc}
FAKE=${HA_FAKE:-tests/homeassistant/ha_rest_fake.py}
PORT=${HA_PORT:-11890}
[ -x "$TPLC" ] || { echo "tplc missing: $TPLC" >&2; exit 77; }
command -v python3 >/dev/null 2>&1 || { echo "python3 missing" >&2; exit 77; }
[ -f "$FAKE" ] || { echo "fake HA server missing" >&2; exit 77; }
pass=0; fail=0
ok()  { echo "PASS $1"; pass=$((pass+1)); }
bad() { echo "FAIL $1"; fail=$((fail+1)); }

WORK=$(mktemp -d)
trap 'kill $SRV_PID 2>/dev/null; rm -rf "$WORK"' EXIT

python3 "$FAKE" "$PORT" >"$WORK/ha.log" 2>&1 &
SRV_PID=$!
sleep 0.5
kill -0 "$SRV_PID" 2>/dev/null || { bad "fake HA start"; \
    cat "$WORK/ha.log"; echo "== $pass pass, $fail fail"; exit 1; }

URL="http://127.0.0.1:$PORT"

if "$TPLC" ha discover --url "$URL" --token test --json >"$WORK/states.json" 2>"$WORK/disc.err" \
   && grep -q 'sensor.outdoor_temperature' "$WORK/states.json" \
   && grep -q '"import_topic": "homeassistant/sensor/outdoor_temperature/state"' "$WORK/states.json"; then
    ok "discover normalizes entities"
else
    bad "discover normalizes entities"; cat "$WORK/disc.err"
fi

"$TPLC" ha discover --url "$URL" --token wrong --json >/dev/null 2>"$WORK/auth.err"
if grep -qi '401' "$WORK/auth.err"; then
    ok "rejects a bad token"
else
    bad "rejects a bad token"
fi

if "$TPLC" ha add --url "$URL" --token test --entity sensor.outdoor_temperature \
       --var OutdoorTemp --out "$WORK/import.st" >/dev/null 2>&1 \
   && grep -q 'ha.Kind := 7;' "$WORK/import.st" \
   && grep -q "ha.Topic := 'homeassistant/sensor/outdoor_temperature/state';" "$WORK/import.st" \
   && grep -q 'OutdoorTemp := ha.OutValue;' "$WORK/import.st"; then
    ok "add imports an HA entity (kind 7)"
else
    bad "add imports an HA entity (kind 7)"
fi

if "$TPLC" ha add --signal 'Main.PV:LREAL:0:pv' --name 'PV' --unit degC \
       --dev-class temperature --out "$WORK/export.st" >/dev/null 2>&1 \
   && grep -q 'ha.Kind := 0;' "$WORK/export.st" \
   && grep -q '    PV : LREAL;' "$WORK/export.st" \
   && grep -q 'ha.Value := PV;' "$WORK/export.st"; then
    ok "add exports a PLC signal (kind 0)"
else
    bad "add exports a PLC signal (kind 0)"
fi

if "$TPLC" ha add --signal 'PV:LREAL:0:pv' --signal 'Pump:BOOL:2:pump' \
       --out "$WORK/group.st" >/dev/null 2>&1 \
   && grep -q 'br1.CHAN\[1\].Kind := 0;' "$WORK/group.st" \
   && grep -q 'br1.CHAN\[2\].Kind := 2;' "$WORK/group.st"; then
    ok "add groups several signals behind FB_HaBridge"
else
    bad "add groups several signals behind FB_HaBridge"
fi

echo "== $pass pass, $fail fail"
[ $fail -eq 0 ]
