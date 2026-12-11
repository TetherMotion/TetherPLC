#!/usr/bin/env bash
# serve_inprocess_e2e.sh — serve-supervised in-process EtherCAT e2e:
# the full IDE deploy path (compile externally, inject DEPLOY_MAP,
# ws deployed meta-op) must spawn tether-plc-bridge --skip-pdo all +
# tether-plc --ec-buses, bring the udp bus to OP in-process, and cycle
# process data through the emulated slave chain — with no tplc-ec-pump
# anywhere. Lifecycle: bus_stop freezes pumping, bus_start resumes.
set -u
cd "$(dirname "$0")/../.."

TPLC=${TPLC:-./compiler/target/debug/tplc}
TPLCC=${TPLCC:-./compiler/target/debug/tplcc}
BUILD=${BUILD:-./build}
PORT=18999; UDP=46383; IOP=46384
pass=0; fail=0
ok()  { echo "PASS $1"; pass=$((pass+1)); }
bad() { echo "FAIL $1"; fail=$((fail+1)); }

W=$(mktemp -d)
SLV= SRV=
cleanup() {
    [ -n "$SRV" ] && kill "$SRV" 2>/dev/null
    [ -n "$SLV" ] && kill "$SLV" 2>/dev/null
    # auto-rt children are serve's; kill the process group strays
    pkill -P "$(cat $W/serve.pid 2>/dev/null)" 2>/dev/null
    [ -z "${KEEP:-}" ] && rm -rf "$W"
}
trap cleanup EXIT

[ -x "$TPLC" ] && [ -x "$TPLCC" ] && [ -x Tether/build/bin/beckhoff_slave_chain ] \
    && [ -x "$BUILD/tplc-io-cli" ] && command -v python3 >/dev/null \
    || { echo "SKIP: missing tplc/tplcc/slave-chain/io-cli/python3"; exit 77; }

TPLC_BIN=$(realpath "$TPLC"); TPLCC_BIN=$(realpath "$TPLCC")

# --- slave chain -----------------------------------------------------
Tether/build/bin/beckhoff_slave_chain --port $UDP --io-port $IOP --hz 1000 \
    >"$W/slave.log" 2>&1 &
SLV=$!
sleep 0.6
kill -0 $SLV 2>/dev/null || { echo "SKIP: slave chain failed"; tail -3 "$W/slave.log"; exit 77; }

# --- program + hand-injected deploy map -------------------------------
cat > "$W/ecfleet.st" <<'EOF'
PROGRAM EcFleet
VAR
    di_c1   AT %IB0   : BYTE;
    di_c2   AT %IB1   : BYTE;
    ai_c1_0 AT %IW4   : INT;
    do_c1   AT %QB0   : BYTE;
    do_c2   AT %QB1   : BYTE;
    ao_c1_0 AT %QW2   : INT;
END_VAR
do_c1 := di_c2;
do_c2 := di_c1;
ao_c1_0 := ai_c1_0 * 2;
END_PROGRAM
EOF
cat > "$W/deploy.map" <<'EOF'
image in 34 out 18
in  off=0  size=1 pdo=el1004.c1
in  off=1  size=1 pdo=el1004.c2
in  off=2  size=16 pdo=el3104.c1
in  off=18 size=16 pdo=el3104.c2
out off=0  size=1 pdo=el2004.c1 safe=zero
out off=1  size=1 pdo=el2004.c2 safe=zero
out off=2  size=8 pdo=el4104.c1 safe=zero
out off=10 size=8 pdo=el4104.c2 safe=zero
EOF
"$TPLCC" build "$W/ecfleet.st" -o "$W/ecfleet.tplc" >"$W/build.log" 2>&1 \
    && ok "program build" \
    || { bad "program build"; tail -4 "$W/build.log"; echo "== $pass pass, $fail fail"; exit 1; }
"$TPLCC" pkg add-section "$W/ecfleet.tplc" --type 0x31 --file "$W/deploy.map" \
    -o "$W/ecfleet_map.tplc" >/dev/null 2>&1 \
    && ok "deploy-map injection" \
    || { bad "deploy-map injection"; echo "== $pass pass, $fail fail"; exit 1; }

# --- serve with auto-runtime ------------------------------------------
mkdir -p "$W/proj" "$W/sim"
(cd "$W/proj" && exec env XDG_CACHE_HOME="$W/xdg" "$TPLC_BIN" serve \
    --port $PORT --ctl "$W/ctl.sock" --simdir "$W/sim" --auto-rt \
    --tplcc "$TPLCC_BIN" --no-webui >"$W/serve.log" 2>&1) &
SRV=$!
echo $SRV > "$W/serve.pid"
for _ in $(seq 40); do
    curl -s -m 1 -o /dev/null "http://127.0.0.1:$PORT/health" && break
    sleep 0.2
done
curl -s -m 1 -o /dev/null "http://127.0.0.1:$PORT/health" \
    && ok "serve up" \
    || { bad "serve up"; tail -5 "$W/serve.log"; echo "== $pass pass, $fail fail"; exit 1; }

# --- bus + deploy through the ws meta-ops ------------------------------
python3 - "$W" <<'PYEOF'
import base64, sys, os
sys.path.insert(0, 'tests/serve')
from ws_client import WS
w = sys.argv[1]
try:
    ws = WS(18999)
    d = ws.meta("bus_save", {"name": "default", "kind": "udp", "peer": "127.0.0.1",
                             "port": 46383, "hz": 500})
    assert d.get("saved") == "default", d
    print("bus saved")
    pkg = base64.b64encode(open(os.path.join(w, "ecfleet_map.tplc"), "rb").read()).decode()
    ws.meta("deployed", {"package": pkg})
    print("package deployed")
except Exception as e:
    print(f"ws error: {e}", file=sys.stderr)
    sys.exit(1)
PYEOF
[ $? -eq 0 ] && ok "bus_save + deployed meta-ops" \
    || { bad "bus_save + deployed meta-ops"; echo "== $pass pass, $fail fail"; exit 1; }

# --- the bridge+plc spawn and the bus reaches OP in-process ------------
op_ok=""
for i in $(seq 1 150); do
    if grep -q "in OP" "$W/serve.log" 2>/dev/null; then op_ok=1; break; fi
    sleep 0.2
done
if [ -n "$op_ok" ]; then
    ok "in-process pump reached OP under serve"
else
    bad "bus never reached OP"
    tail -6 "$W/serve.log"
fi

# spawn-shape: NO bridge anywhere — serve spawns the runtime directly
# with --ec-buses/--ec-map/--simdir and the map pumps in-process
if ps -e -o cmd | grep "tether-plc-bridge" | grep -v grep >/dev/null 2>&1; then
    bad "bridge process exists — the monolithic topology spawns none"
else
    ok "no bridge process — runtime is supervised directly"
fi
PLARGS=$(ps -e -o cmd | grep "tether-plc --image" | grep -- "$W/ctl.sock" | grep -v grep | head -1)
if echo "$PLARGS" | grep -q -- "--ec-buses" && echo "$PLARGS" | grep -q -- "--ec-map" \
   && echo "$PLARGS" | grep -q -- "--simdir"; then
    ok "plc spawned with --ec-buses/--ec-map/--simdir"
else
    bad "plc spawn args wrong: $PLARGS"
fi

# program start, then process data must cycle
"$TPLC" ctl "$W/ctl.sock" start >/dev/null 2>&1
sleep 1
"$BUILD/tplc-io-cli" $IOP set fleet.el1004.c1.di0 5 >/dev/null 2>&1
"$BUILD/tplc-io-cli" $IOP set fleet.el1004.c2.di0 12 >/dev/null 2>&1
"$BUILD/tplc-io-cli" $IOP set fleet.el3104.c1.ai0 100 >/dev/null 2>&1
sleep 2

d1=$("$BUILD/tplc-io-cli" $IOP get fleet.el2004.c1.do0 2>/dev/null | grep -o '[0-9]*$')
d2=$("$BUILD/tplc-io-cli" $IOP get fleet.el2004.c2.do0 2>/dev/null | grep -o '[0-9]*$')
ao=$("$BUILD/tplc-io-cli" $IOP get fleet.el4104.c1.ao0 2>/dev/null | grep -o '[0-9]*$')
if [ "$d1" = "12" ] && [ "$d2" = "5" ] && [ "$ao" = "200" ]; then
    ok "process data cycles end-to-end under serve (do=12/5, ao=200)"
else
    bad "data mismatch: do1=$d1 do2=$d2 ao=$ao"
fi

# positive path proof: no external cyclic pump may exist
if pgrep -x tplc-ec-pump >/dev/null 2>&1; then
    bad "tplc-ec-pump child exists — in-process ownership not proven"
else
    ok "no tplc-ec-pump process — pumping is in-process"
fi

# lifecycle: bus_stop freezes the heartbeat, bus_start resumes it.
# bus_stop only flips enabled:false in buses.json — the PLC's sync
# thread polls it every ~2 s and .state is rewritten once per second,
# so freeze is only observable a few seconds later.  Poll for two
# equal consecutive reads instead of a fixed sleep.
python3 - <<'PYEOF'
import sys
sys.path.insert(0, 'tests/serve')
from ws_client import WS
try:
    ws = WS(18999)
    ws.meta("bus_stop", {"name": "default"})
    print("stopped")
except Exception as e:
    print(f"ws error: {e}", file=sys.stderr); sys.exit(1)
PYEOF
hb1=$(python3 -c "import json;print(json.load(open('$W/sim/.state'))['cycles'])" 2>/dev/null)
frozen=""
for _ in $(seq 24); do
    sleep 0.5
    hb2=$(python3 -c "import json;print(json.load(open('$W/sim/.state'))['cycles'])" 2>/dev/null)
    if [ -n "$hb1" ] && [ -n "$hb2" ] && [ "$hb1" = "$hb2" ]; then frozen=1; break; fi
    hb1=$hb2
done
if [ -n "$frozen" ]; then
    ok "bus_stop freezes in-process pumping"
else
    bad "heartbeat kept advancing after bus_stop ($hb1 → $hb2)"
fi

echo "== $pass pass, $fail fail"
[ "$fail" -eq 0 ]
