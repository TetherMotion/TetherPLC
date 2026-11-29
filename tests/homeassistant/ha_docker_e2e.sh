#!/usr/bin/env bash
# ha_docker_e2e.sh — full end-to-end test against a REAL Home Assistant
# (docker) + mosquitto broker:
#   1. fresh HA container, automated onboarding + token
#   2. mqtt integration via websocket config flow + mosquitto
#   3. REST: discovery scan, state read, service command, state write
#   4. WS: state_changed events mirrored in the PLC (OP5)
#   5. MQTT: discovery export creates a real HA entity
# skips (77) without docker/tplcc/python3.
set -u
cd "$(dirname "$0")/../.."
TPLCC=${TPLCC:-compiler/target/debug/tplcc}
BUILD=${BUILD:-./build}
HAPORT=${HA_E2E_PORT:-8123}
MQPORT=${HA_E2E_MQPORT:-1884}
IMG_HA=${HA_IMG:-homeassistant/home-assistant:stable}
IMG_MQ=${MQ_IMG:-eclipse-mosquitto:2}

command -v docker >/dev/null 2>&1 || { echo "docker missing" >&2; exit 77; }
docker image inspect "$IMG_HA" >/dev/null 2>&1 || { echo "HA image missing (pull homeassistant/home-assistant:stable)" >&2; exit 77; }
docker image inspect "$IMG_MQ" >/dev/null 2>&1 || { echo "mosquitto image missing" >&2; exit 77; }
[ -x "$TPLCC" ] || { echo "tplcc missing" >&2; exit 77; }
[ -x "$BUILD/tether-plc-sim" ] || { echo "tether-plc-sim missing" >&2; exit 77; }
command -v python3 >/dev/null 2>&1 || { echo "python3 missing" >&2; exit 77; }

pass=0; fail=0
ok()  { echo "PASS $1"; pass=$((pass+1)); }
bad() { echo "FAIL $1"; fail=$((fail+1)); }

WORK=$(mktemp -d)
CFGF="$WORK/config"
mkdir -p "$CFGF"
cleanup() {
    docker rm -f ha-e2e-test mq-e2e-test >/dev/null 2>&1
    # config files are root-owned (container writes as root) — scrub
    # them with a throwaway container before rm
    docker run --rm -v "$WORK:/work" "$IMG_MQ"         sh -c 'rm -rf /work/config /work/*' >/dev/null 2>&1
    rm -rf "$WORK" 2>/dev/null
}
trap cleanup EXIT

# ---- mosquitto: allow anonymous for the test ----
cat > "$WORK/mosquitto.conf" <<EOF
listener $MQPORT 0.0.0.0
allow_anonymous true
EOF
docker rm -f mq-e2e-test >/dev/null 2>&1
docker run -d --name mq-e2e-test --network host \
    -v "$WORK/mosquitto.conf:/mosquitto/config/mosquitto.conf" \
    "$IMG_MQ" >/dev/null 2>&1 && ok "mosquitto container" || { bad "mosquitto container"; echo "== $pass pass, $fail fail"; exit 1; }

# ---- HA fresh boot ----
cat > "$CFGF/configuration.yaml" <<EOF
default_config:
api:
websocket_api:
mqtt_statestream:
  base_topic: homeassistant
  publish_attributes: true
logger:
  default: warning
EOF
docker rm -f ha-e2e-test >/dev/null 2>&1
docker run -d --name ha-e2e-test --network host \
    -v "$CFGF:/config" -e TZ=UTC "$IMG_HA" >/dev/null 2>&1 \
    && ok "ha container" || { bad "ha container"; echo "== $pass pass, $fail fail"; exit 1; }

# ---- onboard + token + mqtt config entry ----
TOK=""
for i in $(seq 1 40); do
    sleep 5
    if curl -s --max-time 3 "http://127.0.0.1:$HAPORT/api/onboarding" 2>/dev/null | grep -q step; then
        OUT=$(python3 tests/homeassistant/ha_docker_setup.py \
            "http://127.0.0.1:$HAPORT" 127.0.0.1 "$MQPORT" 2>"$WORK/setup.log")
        if [ -n "$OUT" ]; then TOK=$(echo "$OUT" | tail -1); break; fi
    fi
done
if [ -n "$TOK" ] && [ "${#TOK}" -gt 100 ]; then
    ok "onboarding + access token"
else
    bad "onboarding + access token"; cat "$WORK/setup.log" 2>/dev/null
    echo "== $pass pass, $fail fail"; exit 1
fi
grep -q "mqtt configured: True" "$WORK/setup.log" \
    && ok "mqtt integration configured (ws config flow)" \
    || bad "mqtt integration configured (ws config flow)"

# restart so mqtt_statestream picks up the broker
docker restart ha-e2e-test >/dev/null 2>&1
for i in $(seq 1 30); do
    sleep 4
    code=$(curl -s -o /dev/null -w "%{http_code}" --max-time 3 \
        -H "Authorization: Bearer $TOK" "http://127.0.0.1:$HAPORT/api/states" 2>/dev/null)
    [ "$code" = "200" ] && break
done
[ "$code" = "200" ] && ok "ha back after restart" || bad "ha back after restart"

# ---- REST: discovery scan against the real instance ----
TPLC_HA_TOKEN="$TOK" ./compiler/target/debug/tplc ha discover \
    --url "http://127.0.0.1:$HAPORT" --json >"$WORK/disc.json" 2>"$WORK/disc.err"
if grep -q '"entity_id"' "$WORK/disc.json" 2>/dev/null || grep -q "sun.sun" "$WORK/disc.json" 2>/dev/null; then
    ok "discovery scan (real HA /api/states)"
else
    bad "discovery scan (real HA /api/states)"; head -5 "$WORK/disc.json" "$WORK/disc.err" 2>/dev/null
fi

echo "== phase 1: $pass pass, $fail fail"

# =============== phase 2: PLC-level tests against the real HA ===============

# libraries
"$TPLCC" build --library --name HaApi libraries/homeassistant/ha_api.st \
    -o "$WORK/ha_api.tplc" >/dev/null 2>&1 || { bad "HaApi library build"; echo "== $pass pass, $fail fail"; exit 1; }
"$TPLCC" build --library --name HaBridge libraries/homeassistant/ha_bridge.st \
    -o "$WORK/ha_bridge.tplc" >/dev/null 2>&1 || { bad "HaBridge library build"; echo "== $pass pass, $fail fail"; exit 1; }

# patch token/ports into the case
sed -e "s/@TOK@/$TOK/" -e "s/@MQPORT@/$MQPORT/" \
    tests/homeassistant/ha_real_case.st > "$WORK/ha_real.st"
"$TPLCC" build "$WORK/ha_real.st" \
    --lib "$WORK/ha_api.tplc" --lib "$WORK/ha_bridge.tplc" \
    -o "$WORK/ha_real.tplc" >"$WORK/build2.log" 2>&1 \
    && ok "real-case consumer build" \
    || { bad "real-case consumer build"; cat "$WORK/build2.log"; echo "== $pass pass, $fail fail"; exit 1; }

# seed the events entity so it exists before the PLC subscribes
curl -s --max-time 5 -X POST -H "Authorization: Bearer $TOK" \
    -H "Content-Type: application/json" \
    -d '{"state":"43.0","attributes":{"unit_of_measurement":"degC"}}' \
    "http://127.0.0.1:$HAPORT/api/states/sensor.tplc_evt" >/dev/null 2>&1

# poke loop: alternate 43.0/43.1 so events keep flowing during the sim
(
    for i in $(seq 1 60); do
        if [ $((i % 2)) -eq 0 ]; then V=43.0; else V=43.1; fi
        curl -s --max-time 4 -X POST -H "Authorization: Bearer $TOK" \
            -H "Content-Type: application/json" \
            -d "{\"state\":\"$V\"}" \
            "http://127.0.0.1:$HAPORT/api/states/sensor.tplc_evt" >/dev/null 2>&1
        sleep 0.4
    done
) &
POKE_PID=$!

{
    for i in $(seq 0 900); do
        t=$((i * 10000000))
        if [ "$i" -eq 900 ]; then
            echo "step $i time=$t in 0=00 expect 0=1f"
        else
            echo "step $i time=$t in 0=00"
        fi
    done
} > "$WORK/real.steps"

IMG=/tplc_hareal_$$; CTL="$WORK/real.ctl"
"$BUILD/tether-plc-sim" --image "$IMG" \
    --package "$WORK/ha_real.tplc" \
    --steps "$WORK/real.steps" --plc "$BUILD/tether-plc" \
    --ctl "$CTL" --settle-ms 4000 >"$WORK/sim2.log" 2>&1
rc=$?
kill $POKE_PID 2>/dev/null
if [ $rc -eq 0 ] && grep -q "all matched" "$WORK/sim2.log"; then
    ok "sim: REST write+read, WS push events, MQTT bridge (real HA)"
else
    bad "sim: REST write+read, WS push events, MQTT bridge (real HA)"
    tail -15 "$WORK/sim2.log"
fi

# external verification: the PLC-written state object exists in HA
BODY=$(curl -s --max-time 5 -H "Authorization: Bearer $TOK" \
    "http://127.0.0.1:$HAPORT/api/states/sensor.tplc_e2e" 2>/dev/null)
if echo "$BODY" | grep -q '"state":"42.5"' \
   && echo "$BODY" | grep -q 'measurement'; then
    ok "real HA accepted PLC state write with attributes"
else
    bad "real HA accepted PLC state write with attributes"; echo "$BODY" | head -c 300
fi

# external verification: MQTT discovery created a real entity
ALL=$(curl -s --max-time 5 -H "Authorization: Bearer $TOK" \
    "http://127.0.0.1:$HAPORT/api/states" 2>/dev/null)
if echo "$ALL" | grep -q 'e2e_temp'; then
    ok "MQTT discovery created entity in real HA"
else
    bad "MQTT discovery created entity in real HA"
fi

echo "== $pass pass, $fail fail"
[ $fail -eq 0 ]
