#!/usr/bin/env bash
# ha_ws_io.sh — FB_HaApi OP5 websocket subscription e2e: upgrade,
# auth, subscribe, state_changed events mirrored to OUT*/RX* pins.
set -u
cd "$(dirname "$0")/../.."
TPLCC=${TPLCC:-compiler/target/debug/tplcc}
BUILD=${BUILD:-./build}
FAKE=${HA_WS_FAKE:-tests/homeassistant/ha_ws_fake.py}
PORT=${HA_WS_PORT:-11892}
[ -x "$TPLCC" ] || { echo "tplcc missing: $TPLCC" >&2; exit 77; }
[ -x "$BUILD/tether-plc-sim" ] || { echo "tether-plc-sim missing" >&2; exit 77; }
command -v python3 >/dev/null 2>&1 || { echo "python3 missing" >&2; exit 77; }
pass=0; fail=0
ok()  { echo "PASS $1"; pass=$((pass+1)); }
bad() { echo "FAIL $1"; fail=$((fail+1)); }

WORK=$(mktemp -d)
FRAMES="$WORK/frames.jsonl"
trap 'kill $SRV_PID 2>/dev/null; rm -rf "$WORK"' EXIT

python3 "$FAKE" "$PORT" "$FRAMES" >"$WORK/srv.log" 2>&1 &
SRV_PID=$!
sleep 0.7
kill -0 "$SRV_PID" 2>/dev/null || { bad "ws fake start"; cat "$WORK/srv.log"; \
    echo "== $pass pass, $fail fail"; exit 1; }

"$TPLCC" build tests/homeassistant/ha_ws_case.st \
    -o "$WORK/ha_ws_case.tplc" >"$WORK/build.log" 2>&1 \
    && ok "ws consumer build" \
    || { bad "ws consumer build"; cat "$WORK/build.log"; echo "== $pass pass, $fail fail"; exit 1; }

{
    for i in $(seq 0 400); do
        t=$((i * 10000000))
        if [ "$i" -eq 400 ]; then
            echo "step $i time=$t in 0=00 expect 0=07"
        else
            echo "step $i time=$t in 0=00"
        fi
    done
} > "$WORK/ws.steps"

IMG=/tplc_haws_$$; CTL="$WORK/ws.ctl"
"$BUILD/tether-plc-sim" --image "$IMG" \
    --package "$WORK/ha_ws_case.tplc" \
    --steps "$WORK/ws.steps" --plc "$BUILD/tether-plc" \
    --ctl "$CTL" --settle-ms 1500 >"$WORK/sim.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "all matched" "$WORK/sim.log"; then
    ok "sim replay: ws upgrade+auth+subscribe+events"
else
    bad "sim replay: ws upgrade+auth+subscribe+events"
    tail -20 "$WORK/sim.log"
fi

if grep -q '"type":"auth"' "$FRAMES" && grep -q '"access_token":"test"' "$FRAMES"; then
    ok "client sent auth with token"
else
    bad "client sent auth with token"; cat "$FRAMES"
fi

if grep -q '"type":"subscribe_events"' "$FRAMES"; then
    ok "client subscribed to events"
else
    bad "client subscribed to events"; cat "$FRAMES"
fi

echo "== $pass pass, $fail fail"
[ $fail -eq 0 ]
