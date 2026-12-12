#!/usr/bin/env bash
# ha_hmi_io.sh — Home Assistant HMI kinds e2e: select/light/cover/
# climate (kinds 8-11).  Builds libraries/homeassistant/ha_bridge.st
# as a --library package, starts the python fake MQTT broker with
# --inject commands (HA->PLC direction) and --logpub, replays
# ha_hmi_case.st through tether-plc-sim, and greps the broker log
# for the discovery JSON each kind must publish.  Skips (77) when
# the toolchain/broker is missing.
set -u
cd "$(dirname "$0")/../.."
TPLCC=${TPLCC:-compiler/target/debug/tplcc}
BUILD=${BUILD:-./build}
FAKE=${MQTT_FAKE:-tests/compat/mqtt_broker_fake.py}
PORT=${MQTT_PORT:-11884}
[ -x "$TPLCC" ] || { echo "tplcc missing: $TPLCC" >&2; exit 77; }
[ -x "$BUILD/tether-plc-sim" ] || { echo "tether-plc-sim missing" >&2; exit 77; }
command -v python3 >/dev/null 2>&1 || { echo "python3 missing" >&2; exit 77; }
[ -f "$FAKE" ] || { echo "mqtt_broker_fake missing" >&2; exit 77; }
pass=0; fail=0
ok()  { echo "PASS $1"; pass=$((pass+1)); }
bad() { echo "FAIL $1"; fail=$((fail+1)); }

WORK=$(mktemp -d)
SRV_LOG="$WORK/broker.log"
trap 'kill $SRV_PID 2>/dev/null; rm -rf "$WORK"' EXIT

# inject delays count from each topic's subscription (broker-gated)
python3 "$FAKE" "$PORT" --logpub \
    --inject 'tether/hmi1/mode_sel/set|manual|0.3' \
    --inject 'tether/hmi1/lampa/br/set|65|0.5' \
    --inject 'tether/hmi1/lampb/set|OFF|0.7' \
    --inject 'tether/hmi1/shutter/pos/set|42|0.9' \
    --inject 'tether/hmi1/shutter/set|OPEN|1.1' \
    --inject 'tether/hmi1/thermo/tt/set|22.5|1.3' \
    --inject 'tether/hmi1/thermo/m/set|heat|1.5' \
    >"$SRV_LOG" 2>&1 &
SRV_PID=$!
sleep 0.7
kill -0 "$SRV_PID" 2>/dev/null || { bad "broker fake start"; \
    cat "$SRV_LOG"; echo "== $pass pass, $fail fail"; exit 1; }

"$TPLCC" build --library --name HaBridge \
    libraries/homeassistant/ha_bridge.st -o "$WORK/ha_bridge.tplc" \
    >/dev/null 2>&1 \
    && ok "HaBridge library" || { bad "HaBridge library"; \
         "$TPLCC" build --library --name HaBridge \
             libraries/homeassistant/ha_bridge.st -o /dev/null; \
         echo "== $pass pass, $fail fail"; exit 1; }

"$TPLCC" build tests/homeassistant/ha_hmi_case.st \
    --lib "$WORK/ha_bridge.tplc" \
    -o "$WORK/ha_hmi_case.tplc" >/dev/null 2>&1 \
    && ok "consumer build with --lib" \
    || { bad "consumer build with --lib"; \
         echo "== $pass pass, $fail fail"; exit 1; }

{
    for i in $(seq 0 800); do
        t=$((i * 10000000))
        if [ "$i" -eq 799 ]; then
            echo "step $i time=$t in 0=00 expect 0=ff0f0000"
        else
            echo "step $i time=$t in 0=00"
        fi
    done
} > "$WORK/ha.steps"

IMG=/tplc_hahmi_$$; CTL="$WORK/ha.ctl"
"$BUILD/tether-plc-sim" --image "$IMG" --package "$WORK/ha_hmi_case.tplc" \
    --steps "$WORK/ha.steps" --plc "$BUILD/tether-plc" \
    --ctl "$CTL" --settle-ms 1500 >"$WORK/sim.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "all matched" "$WORK/sim.log"; then
    ok "sim replay: HMI kinds connect/discovery/pub/sub/e2e"
else
    bad "sim replay: HMI kinds connect/discovery/pub/sub/e2e"
    tail -20 "$WORK/sim.log"
fi

# ---- discovery JSON content (retained config publishes) ----
# select: component topic + options array + state/command topics
if grep -q '^PUB homeassistant/select/hmi1/mode_sel/config ' "$SRV_LOG" \
   && grep '^PUB homeassistant/select/hmi1/mode_sel/config ' "$SRV_LOG" \
      | grep -q '"ops":\["off","auto","manual"\]' \
   && grep '^PUB homeassistant/select/hmi1/mode_sel/config ' "$SRV_LOG" \
      | grep -q '"cmd_t":"tether/hmi1/mode_sel/set"' \
   && grep '^PUB homeassistant/select/hmi1/mode_sel/config ' "$SRV_LOG" \
      | grep -qF '"name":"Mode \"sel\" \\ unit"'; then
    ok "select discovery: component + ops + cmd_t + escaped name"
else
    bad "select discovery: component + ops + cmd_t + escaped name"
    grep 'select/hmi1' "$SRV_LOG" | tail -3
fi

# light: brightness topics + scale 100 (both lamps)
if grep '^PUB homeassistant/light/hmi1/lampa/config ' "$SRV_LOG" \
      | grep -q '"bri_cmd_t":"tether/hmi1/lampa/br/set"' \
   && grep '^PUB homeassistant/light/hmi1/lampa/config ' "$SRV_LOG" \
      | grep -q '"bri_stat_t":"tether/hmi1/lampa/br"' \
   && grep '^PUB homeassistant/light/hmi1/lampa/config ' "$SRV_LOG" \
      | grep -q '"bri_scl":100' \
   && grep -q '^PUB homeassistant/light/hmi1/lampb/config ' "$SRV_LOG"; then
    ok "light discovery: bri topics + scale"
else
    bad "light discovery: bri topics + scale"
    grep 'light/hmi1' "$SRV_LOG" | tail -3
fi

# cover: position topics, no stat_t (position-derived state)
if grep '^PUB homeassistant/cover/hmi1/shutter/config ' "$SRV_LOG" \
      | grep -q '"pos_t":"tether/hmi1/shutter/pos"' \
   && grep '^PUB homeassistant/cover/hmi1/shutter/config ' "$SRV_LOG" \
      | grep -q '"set_pos_t":"tether/hmi1/shutter/pos/set"'; then
    ok "cover discovery: pos topics"
else
    bad "cover discovery: pos topics"
    grep 'cover/hmi1' "$SRV_LOG" | tail -3
fi

# climate: all five topics + default modes + min/max/step
if grep '^PUB homeassistant/climate/hmi1/thermo/config ' "$SRV_LOG" \
      | grep -q '"curr_temp_t":"tether/hmi1/thermo/ct"' \
   && grep '^PUB homeassistant/climate/hmi1/thermo/config ' "$SRV_LOG" \
      | grep -q '"temp_cmd_t":"tether/hmi1/thermo/tt/set"' \
   && grep '^PUB homeassistant/climate/hmi1/thermo/config ' "$SRV_LOG" \
      | grep -q '"mode_cmd_t":"tether/hmi1/thermo/m/set"' \
   && grep '^PUB homeassistant/climate/hmi1/thermo/config ' "$SRV_LOG" \
      | grep -q '"modes":\["off","heat","auto"\]' \
   && grep '^PUB homeassistant/climate/hmi1/thermo/config ' "$SRV_LOG" \
      | grep -q '"min_temp":5' \
   && grep '^PUB homeassistant/climate/hmi1/thermo/config ' "$SRV_LOG" \
      | grep -q '"temp_step":0.5' \
   && grep '^PUB homeassistant/climate/hmi1/thermo/config ' "$SRV_LOG" \
      | grep -q '"temp_unit":"C"'; then
    ok "climate discovery: topics + modes + range + temp_unit"
else
    bad "climate discovery: topics + modes + range"
    grep 'climate/hmi1' "$SRV_LOG" | tail -3
fi

# ---- state publishes land on the per-aspect topics ----
if grep -q '^PUB tether/hmi1/lampa/br ' "$SRV_LOG" \
   && grep -q '^PUB tether/hmi1/thermo/ct 19.5' "$SRV_LOG" \
   && grep -q '^PUB tether/hmi1/thermo/tt 21' "$SRV_LOG" \
   && grep -q '^PUB tether/hmi1/thermo/m off' "$SRV_LOG"; then
    ok "state publishes: brightness + climate aspects"
else
    bad "state publishes: brightness + climate aspects"
    grep '^PUB tether/hmi1' "$SRV_LOG" | tail -8
fi

# discovery retraction: disabling ch4 (cover) must publish an EMPTY
# retained payload on its config topic — HA deletes the entity
if grep -q '^PUB homeassistant/cover/hmi1/shutter/config $' "$SRV_LOG" \
   && grep -q '^PUB homeassistant/cover/hmi1/shutter/config {"name"' "$SRV_LOG"; then
    ok "discovery retraction: empty retained config on disable"
else
    bad "discovery retraction: empty retained config on disable"
    grep 'cover/hmi1/shutter/config' "$SRV_LOG" | tail -4
fi

# select AutoWr must republish the latched option as state; the
# brightness latch must republish aspect state on the bri topic
if grep -q '^PUB tether/hmi1/mode_sel/state manual' "$SRV_LOG" \
   && grep -q '^PUB tether/hmi1/lampa/br 65' "$SRV_LOG" \
   && grep -q '^PUB tether/hmi1/lampa/state ON' "$SRV_LOG" \
   && grep -q '^PUB tether/hmi1/shutter/pos 42' "$SRV_LOG" \
   && grep -q '^PUB tether/hmi1/thermo/tt 22.5' "$SRV_LOG" \
   && grep -q '^PUB tether/hmi1/thermo/m heat' "$SRV_LOG"; then
    ok "AutoWr state republishes (select/light/cover/climate)"
else
    bad "AutoWr state republishes (select/light/cover/climate)"
    grep '^PUB tether/hmi1' "$SRV_LOG" | tail -10
fi

echo "== $pass pass, $fail fail"
[ $fail -eq 0 ]
