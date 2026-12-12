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

# the config flow returns create_entry while HA still has the entry
# only in memory — restarting before .storage flushes silently drops
# it (seen as missing mqtt entry + dead discovery path).  Wait for
# the entry to hit the .storage file, then give the save a beat
# before bouncing.
mqtt_entry=""
for i in $(seq 1 30); do
    sleep 2
    # ground truth is the .storage file itself — the entries API
    # reads in-memory state which can be ahead of the flush
    docker exec ha-e2e-test sh -c \
        'grep -q "\"domain\": *\"mqtt\"\|\"domain\":\"mqtt\"" /config/.storage/core.config_entries' \
        2>/dev/null && { mqtt_entry=1; break; }
done
if [ -n "$mqtt_entry" ]; then
    ok "mqtt config entry persisted"
    sleep 5
else
    bad "mqtt config entry persisted"
fi

# restart so mqtt_statestream picks up the broker
docker restart ha-e2e-test >/dev/null 2>&1
for i in $(seq 1 30); do
    sleep 4
    code=$(curl -s -o /dev/null -w "%{http_code}" --max-time 3 \
        -H "Authorization: Bearer $TOK" "http://127.0.0.1:$HAPORT/api/states" 2>/dev/null)
    [ "$code" = "200" ] && break
done
[ "$code" = "200" ] && ok "ha back after restart" || bad "ha back after restart"

# MQTT-discovery readiness gate: the mqtt integration connects and
# processes retained configs on its own schedule after restart —
# publish a probe config and wait for the entity before trusting any
# discovery assertion below.
docker exec mq-e2e-test mosquitto_pub -h 127.0.0.1 -p "$MQPORT" \
    -t 'homeassistant/sensor/e2e_probe/config' -r -q 1 \
    -m '{"name":"Probe","stat_t":"tether/e2e_probe/state","avty_t":"tether/e2e_probe/avail","pl_avail":"ON","pl_not_avail":"OFF","dev":{"ids":["tplc_probe"],"name":"tplc_probe"},"uniq_id":"tplc_probe-probe"}'
docker exec mq-e2e-test mosquitto_pub -h 127.0.0.1 -p "$MQPORT" \
    -t 'tether/e2e_probe/avail' -m 'ON' -r -q 1
probe=""
for i in $(seq 1 45); do
    sleep 2
    ALL=$(curl -s --max-time 5 -H "Authorization: Bearer $TOK" \
        "http://127.0.0.1:$HAPORT/api/states" 2>/dev/null)
    # modern HA names MQTT entities <device>_<object> — the probe's
    # device is tplc_probe, its name Probe -> sensor.tplc_probe_probe
    echo "$ALL" | grep -q 'tplc_probe' && { probe=1; break; }
done
[ -n "$probe" ] && ok "mqtt discovery path live in real HA" \
    || bad "mqtt discovery path live in real HA"

# ---- REST: discovery scan against the real instance ----
# right after restart /api/states can return 200 with an empty list while
# HA is still registering entities — retry until it is populated.
for i in $(seq 1 6); do
    TPLC_HA_TOKEN="$TOK" ./compiler/target/debug/tplc ha discover \
        --url "http://127.0.0.1:$HAPORT" --json >"$WORK/disc.json" 2>"$WORK/disc.err"
    grep -q "sun.sun" "$WORK/disc.json" 2>/dev/null && break
    sleep 10
done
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
    --ctl "$CTL" --settle-ms 4000 --hold-ms 1 >"$WORK/sim2.log" 2>&1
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

# external verification: MQTT discovery created a real entity.
# HA processes discovery configs asynchronously — the mqtt integration
# subscribes, matches, and registers entities on its own schedule, so
# poll instead of racing a single query.
found=""
for try in $(seq 1 15); do
    ALL=$(curl -s --max-time 5 -H "Authorization: Bearer $TOK" \
        "http://127.0.0.1:$HAPORT/api/states" 2>/dev/null)
    if echo "$ALL" | grep -q 'e2e_temp'; then found=1; break; fi
    sleep 1
done
if [ -n "$found" ]; then
    ok "MQTT discovery created entity in real HA"
else
    bad "MQTT discovery created entity in real HA"
fi

echo "== phase 2: $pass pass, $fail fail"

# =============== phase 2b: real-HA MQTT discovery, kinds 8-11 ===============
# The fake-broker e2e proves OUR json is well-formed; this proves real HA
# ACCEPTS the discovery configs and that commands published to the cmd
# topics flow back through the bridge into entity state.  A realtime
# tether-plc stays up while curl/mosquitto_pub do the poking.

sed -e "s/@MQPORT@/$MQPORT/" \
    tests/homeassistant/ha_hmi_real.st > "$WORK/ha_hmi_real.st"
"$TPLCC" build "$WORK/ha_hmi_real.st" \
    --lib "$WORK/ha_bridge.tplc" \
    -o "$WORK/ha_hmi_real.tplc" >"$WORK/build_hmi.log" 2>&1 \
    && ok "hmi-real consumer build" \
    || { bad "hmi-real consumer build"; cat "$WORK/build_hmi.log"; echo "== $pass pass, $fail fail"; exit 1; }

# realtime plc, not the sim: the bridge's CycleTime/timers need a live
# clock and the checks below take minutes of wall time
IMG=/tplc_hahmi_$$
"$BUILD/tplc-image" create "$IMG" 64 64 >/dev/null 2>&1
"$BUILD/tether-plc" --image "$IMG" \
    --package "$WORK/ha_hmi_real.tplc" \
    --ctl "$WORK/hmi.ctl" >"$WORK/plc_hmi.log" 2>&1 &
PLC_HMI=$!
cleanup_hmi() {
    kill $PLC_HMI 2>/dev/null
    "$BUILD/tplc-image" unlink "$IMG" >/dev/null 2>&1
}
trap 'cleanup_hmi; cleanup' EXIT

ha_state() { curl -s --max-time 5 -H "Authorization: Bearer $TOK" \
    "http://127.0.0.1:$HAPORT/api/states/$1" 2>/dev/null; }
# find an entity whose id matches <domain>.*<substr> — modern HA names
# MQTT entities <device>_<name>, not the bare discovery object_id.
# prints the entity_id on success.
find_entity() { # domain substr
    for i in $(seq 1 45); do
        ID=$(curl -s --max-time 5 -H "Authorization: Bearer $TOK" \
            "http://127.0.0.1:$HAPORT/api/states" 2>/dev/null \
            | grep -o "\"entity_id\":\"$1\.[^\"]*$2[^\"]*\"" \
            | head -1 | cut -d'"' -f4)
        [ -n "$ID" ] && { echo "$ID"; return 0; }
        sleep 2
    done
    return 1
}
# poll until a jq-less substring match appears in the entity state
wait_state() { # entity_id substr
    for i in $(seq 1 20); do
        B=$(ha_state "$1")
        echo "$B" | grep -q "$2" && { echo "$B"; return 0; }
        sleep 1
    done
    return 1
}
mqpub() { docker exec mq-e2e-test mosquitto_pub \
    -h 127.0.0.1 -p "$MQPORT" -t "$1" -m "$2" -q 1; }

# give the bridge a moment to connect + publish discovery configs
sleep 8

# ---- select (e2e_mode) ----
if EID=$(find_entity select e2e_mode); then
    ok "real HA: select entity discovered ($EID)"
    if B=$(wait_state "$EID" '"state":"off"'); then
        ok "select initial state off"
    else
        bad "select initial state off"; ha_state "$EID" | head -c 200
    fi
    mqpub 'tether/tplc_hmi/e2e_mode/set' 'manual'
    if B=$(wait_state "$EID" '"state":"manual"'); then
        ok "select command roundtrip (set -> state)"
    else
        bad "select command roundtrip (set -> state)"; ha_state "$EID" | head -c 200
    fi
else
    bad "real HA: select entity discovered"
fi

# ---- light (e2e_lamp) ----
if EID=$(find_entity light e2e_lamp); then
    ok "real HA: light entity discovered ($EID)"
    mqpub 'tether/tplc_hmi/e2e_lamp/set' 'ON'
    if B=$(wait_state "$EID" '"state":"on"'); then
        ok "light ON command roundtrip"
    else
        bad "light ON command roundtrip"; ha_state "$EID" | head -c 200
    fi
    mqpub 'tether/tplc_hmi/e2e_lamp/br/set' '65'
    # bri_scl=100 → HA scales 65 to ~166/255; accept the 16x ballpark
    if B=$(wait_state "$EID" '"brightness":16'); then
        ok "light brightness command roundtrip (65% -> ~166)"
    else
        bad "light brightness command roundtrip"; ha_state "$EID" | head -c 300
    fi
else
    bad "real HA: light entity discovered"
fi

# ---- cover (e2e_shutter) ----
if EID=$(find_entity cover e2e_shutter); then
    ok "real HA: cover entity discovered ($EID)"
    mqpub 'tether/tplc_hmi/e2e_shutter/pos/set' '40'
    if B=$(wait_state "$EID" '"current_position":40'); then
        ok "cover position command roundtrip"
    else
        bad "cover position command roundtrip"; ha_state "$EID" | head -c 300
    fi
    mqpub 'tether/tplc_hmi/e2e_shutter/set' 'OPEN'
    if B=$(wait_state "$EID" '"state":"open"'); then
        ok "cover OPEN command roundtrip"
    else
        bad "cover OPEN command roundtrip"; ha_state "$EID" | head -c 200
    fi
else
    bad "real HA: cover entity discovered"
fi

# ---- climate (e2e_thermo) ----
if EID=$(find_entity climate e2e_thermo); then
    ok "real HA: climate entity discovered ($EID)"
    if B=$(wait_state "$EID" '"temperature":21'); then
        ok "climate initial target temp"
    else
        bad "climate initial target temp"; ha_state "$EID" | head -c 300
    fi
    mqpub 'tether/tplc_hmi/e2e_thermo/tt/set' '22.5'
    if B=$(wait_state "$EID" '"temperature":22.5'); then
        ok "climate set_temperature roundtrip"
    else
        bad "climate set_temperature roundtrip"; ha_state "$EID" | head -c 300
    fi
    mqpub 'tether/tplc_hmi/e2e_thermo/m/set' 'heat'
    # climate reports hvac mode as the entity state itself, not an
    # hvac_mode attribute — "state":"heat" is the roundtrip proof
    if B=$(wait_state "$EID" '"state":"heat"'); then
        ok "climate hvac_mode roundtrip"
    else
        bad "climate hvac_mode roundtrip"; ha_state "$EID" | head -c 300
    fi
else
    bad "real HA: climate entity discovered"
fi

cleanup_hmi
echo "== phase 2b: $pass pass, $fail fail"

# =============== phase 3: generated --link api/auto code, runtime ===============

TPLCBIN=compiler/target/debug/tplc
if [ -x "$TPLCBIN" ]; then
    "$TPLCBIN" ha add --link api --ha-url "http://127.0.0.1:$HAPORT" \
        --ha-token "$TOK" --signal 'Main.PV:LREAL:0:genpv' \
        --state-class measurement --precision 1 --unit '%' --dev-class humidity \
        --out "$WORK/gen_api.st" >/dev/null 2>&1 \
        && ok "generate --link api" || bad "generate --link api"
    "$TPLCBIN" ha add --link auto --ha-url "http://127.0.0.1:$HAPORT" \
        --ha-token "$TOK" --device tplc_e2e --host 127.0.0.1 --port $MQPORT \
        --signal 'Main.Hum:LREAL:0:genhum' \
        --out "$WORK/gen_auto.st" >/dev/null 2>&1 \
        && ok "generate --link auto" || bad "generate --link auto"

    # wrapper: drive PV/Hum, watch Connected
    cat > "$WORK/gen_case.st" <<'STEOF'
PROGRAM ha_gen_case
VAR
    api : FB_HaGenApi;
    auto : FB_HaGenAuto;
    st : INT;
    cA, cS : BOOL;
    mask AT %QD0 : UDINT;
END_VAR
    IF st = 0 THEN
        st := 1;
    END_IF;
    api(PV := 55.5);
    auto(Hum := 66.5);
    IF api.Connected THEN cA := TRUE; END_IF;
    IF auto.Connected THEN cS := TRUE; END_IF;
    mask := 0;
    IF cA THEN mask := mask + 1; END_IF;
    IF cS THEN mask := mask + 2; END_IF;
END_PROGRAM
STEOF
    # generated FBs are libraries; rename for the two instances
    sed 's/FUNCTION_BLOCK FB_HaGenerated/FUNCTION_BLOCK FB_HaGenApi/' "$WORK/gen_api.st" > "$WORK/gen_api_lib.st"
    sed 's/FUNCTION_BLOCK FB_HaGenerated/FUNCTION_BLOCK FB_HaGenAuto/' "$WORK/gen_auto.st" > "$WORK/gen_auto_lib.st"
    "$TPLCC" build --library --name HaEntity libraries/homeassistant/ha_entity.st \
        --lib "$WORK/ha_bridge.tplc" -o "$WORK/ha_entity.tplc" >/dev/null 2>&1 \
        || { bad "HaEntity library build"; echo "== $pass pass, $fail fail"; exit 1; }
    "$TPLCC" build --library --name HaSync libraries/homeassistant/ha_sync.st \
        --lib "$WORK/ha_entity.tplc" --lib "$WORK/ha_api.tplc" --lib "$WORK/ha_bridge.tplc" \
        -o "$WORK/ha_sync.tplc" >/dev/null 2>&1 || { bad "HaSync library build"; echo "== $pass pass, $fail fail"; exit 1; }
    okgen=1
    "$TPLCC" build --library --name GenApi "$WORK/gen_api_lib.st" \
        --lib "$WORK/ha_api.tplc" -o "$WORK/gen_api.tplc" >/dev/null 2>&1 || okgen=0
    "$TPLCC" build --library --name GenAuto "$WORK/gen_auto_lib.st" \
        --lib "$WORK/ha_sync.tplc" -o "$WORK/gen_auto.tplc" >/dev/null 2>&1 || okgen=0
    [ $okgen -eq 1 ] && ok "generated libraries compile" || bad "generated libraries compile"

    "$TPLCC" build "$WORK/gen_case.st" \
        --lib "$WORK/gen_api.tplc" --lib "$WORK/gen_auto.tplc" \
        --lib "$WORK/ha_api.tplc" --lib "$WORK/ha_sync.tplc" \
        --lib "$WORK/ha_entity.tplc" --lib "$WORK/ha_bridge.tplc" \
        -o "$WORK/gen_case.tplc" >"$WORK/build3.log" 2>&1 \
        && ok "generated consumer build" \
        || { bad "generated consumer build"; cat "$WORK/build3.log"; echo "== $pass pass, $fail fail"; exit 1; }

    {
        for i in $(seq 0 600); do
            t=$((i * 10000000))
            if [ "$i" -eq 600 ]; then
                echo "step $i time=$t in 0=00 expect 0=03"
            else
                echo "step $i time=$t in 0=00"
            fi
        done
    } > "$WORK/gen.steps"
    IMG=/tplc_hagen_$$; CTL="$WORK/gen.ctl"
    "$BUILD/tether-plc-sim" --image "$IMG" \
        --package "$WORK/gen_case.tplc" \
        --steps "$WORK/gen.steps" --plc "$BUILD/tether-plc" \
        --ctl "$CTL" --settle-ms 3000 --hold-ms 1 >"$WORK/sim3.log" 2>&1
    rc=$?
    if [ $rc -eq 0 ] && grep -q "all matched" "$WORK/sim3.log"; then
        ok "sim: generated api+auto blocks Connected (real HA)"
    else
        bad "sim: generated api+auto blocks Connected (real HA)"
        tail -8 "$WORK/sim3.log"
    fi

    # external: the api-mode state write landed in HA
    BODY=$(curl -s --max-time 5 -H "Authorization: Bearer $TOK" \
        "http://127.0.0.1:$HAPORT/api/states/sensor.genpv" 2>/dev/null)
    echo "$BODY" | grep -q '"state":"55.5' \
        && ok "api-mode generated state write in real HA" \
        || { bad "api-mode generated state write in real HA"; echo "$BODY" | head -c 200; }
fi

echo "== $pass pass, $fail fail"
[ $fail -eq 0 ]
