#!/usr/bin/env bash
# In-process EtherCAT master e2e (udp slave chain): NO tplc-ec-pump
# child anywhere — the cyclic master is a pump thread inside
# tether-plc itself, driven by buses.json + --ec-map:
#
#   beckhoff_slave_chain (Tether udp slave emulation)
#     -> tether-plc in-process LogicalBusMaster (LRW)
#     -> EcPumpThread -> %I -> scan -> %Q -> LRW -> slave outputs
#
# The bridge still supervises the PLC and owns the image, but it must
# NOT copy pdo channels (--skip-pdo all): they are owned in-process.
#
# Proves positively that traffic takes the in-process path:
#   - no tplc-ec-pump process exists at any point
#   - <simdir>/.state carries "inprocess": true with a fresh heartbeat
#   - the full slave->PLC->slave round trip produces exact values
#
# Skips (77) when the Tether/build tree or the toolchain is missing.
set -uo pipefail
cd "$(dirname "$0")/../.."

BUILD=${BUILD:-build}
TETHER_DIR=${TETHER_DIR:-Tether}
TETHER_BIN=${TETHER_BIN:-$TETHER_DIR/build/bin/beckhoff_slave_chain}
WORK=$(mktemp -d)
SIM=$WORK/sim
CTL=$WORK/ctl.sock
IMG=/tplc_inproc_e2e.$$
SLAVE_PID= BRIDGE_PID=

cleanup() {
    [ -n "$BRIDGE_PID" ] && kill "$BRIDGE_PID" 2>/dev/null
    [ -n "$SLAVE_PID" ]  && kill "$SLAVE_PID" 2>/dev/null
    sleep 0.3
    pkill -f "beckhoff_slave_chain.*--port ${UDP_PORT:-0}" 2>/dev/null
    rm -f /dev/shm/tplc_inproc_e2e.$$
    rm -rf "$WORK"
}
trap cleanup EXIT

pass=0; fail=0
ok()  { pass=$((pass+1)); echo "PASS $1"; }
bad() { fail=$((fail+1)); echo "FAIL $1"; }

# ---- prerequisites ---------------------------------------------------------
[ -x "$TETHER_BIN" ] || { echo "SKIP: no $TETHER_BIN (build Tether)"; exit 77; }
[ -x "$BUILD/tether-plc-bridge" ] || { echo "SKIP: no tether-plc-bridge"; exit 77; }
[ -x "$BUILD/tplc-io-cli" ] || { echo "SKIP: no tplc-io-cli"; exit 77; }
[ -x "$BUILD/tplc-image" ] || { echo "SKIP: no tplc-image"; exit 77; }

# in-process master support must be compiled into tether-plc
if ! grep -q TPLC_ENABLE_ECMASTER "$BUILD/CMakeCache.txt" 2>/dev/null \
   && ! grep -aq "EtherCAT bus" "$BUILD/tether-plc" 2>/dev/null; then
    echo "SKIP: tether-plc built without in-process EC master"
    exit 77
fi

# tplcc needs an LLVM-23 toolchain — locate one if not already on PATH
if [ -z "${LLVM_SYS_231_PREFIX:-}" ]; then
    for p in /home/uli/llvm23root/usr/lib/llvm-23 /home/uli/llvm23/usr /opt/llvm23 /usr/lib/llvm-23; do
        if [ -x "$p/bin/llvm-config-23" ] || [ -x "$p/bin/llvm-config" ]; then
            export LLVM_SYS_231_PREFIX=$p
            export PATH="$p/bin:$PATH"
            break
        fi
    done
fi
TPLCC=${TPLCC:-./compiler/target/debug/tplcc}
[ -x "$TPLCC" ] || { echo "SKIP: no tplcc"; exit 77; }

# ---- ports -----------------------------------------------------------------
read -r UDP_PORT SLAVE_IO <<<"$(python3 - <<'PY'
import socket
ports = []
for _ in range(2):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    ports.append(s.getsockname()[1])
    s.close()
print(*ports)
PY
)"

# ---- PLC program + map + buses.json ----------------------------------------
# EL3104's real SII layout is 4 bytes/channel (2 status bytes + int16
# value): analog inputs land at byte offsets 2/6/10/14 inside each
# 16-byte endpoint window.
cat > $WORK/ecfleet.st <<'EOF'
PROGRAM EcFleet
VAR
    di_c1   AT %IB0   : BYTE;
    di_c2   AT %IB1   : BYTE;
    ai_c1_0 AT %IW4   : INT;
    ai_c1_1 AT %IW8   : INT;
    do_c1   AT %QB0   : BYTE;
    do_c2   AT %QB1   : BYTE;
    ao_c1_0 AT %QW2   : INT;
    ao_c1_1 AT %QW4   : INT;
    ao_c1_3 AT %QW8   : INT;
END_VAR
do_c1 := di_c2;
do_c2 := di_c1;
ao_c1_0 := ai_c1_0 * 2;
ao_c1_1 := ai_c1_1 + 100;
ao_c1_3 := 0 - ai_c1_0;
END_PROGRAM
EOF
mkdir -p "$SIM"
cat > $SIM/map.txt <<'EOF'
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
cat > "$SIM/buses.json" <<EOF
{"buses":[{"name":"default","kind":"udp","peer":"127.0.0.1","port":$UDP_PORT,"iface":"","hz":500,"enabled":true}]}
EOF

$TPLCC build $WORK/ecfleet.st -o $WORK/ecfleet.tplc >/dev/null \
    || { echo "FAIL: tplcc build failed"; exit 1; }

# ---- IO helpers ------------------------------------------------------------
IOCLI=$BUILD/tplc-io-cli
io_get() { $IOCLI "$1" get "$2" 2>/dev/null; }
io_set() { $IOCLI "$1" set "$2" "$3" >/dev/null 2>&1; }

wait_io() { # <io-port> <name> <expected> <timeout_s>
    local port=$1 name=$2 want=$3 tmo=${4:-15} i got
    for ((i = 0; i < tmo * 10; i++)); do
        got=$(io_get "$port" "$name")
        [ "$got" = "$want" ] && return 0
        sleep 0.1
    done
    echo "  timeout: $name = '${got:-?}' want $want"
    return 1
}

# ---- start the slave chain ONLY — no pump process anywhere -----------------
"$TETHER_BIN" --port "$UDP_PORT" --io-port "$SLAVE_IO" --hz 1000 \
    >$WORK/slave.log 2>&1 &
SLAVE_PID=$!
sleep 1
kill -0 "$SLAVE_PID" 2>/dev/null || { echo "SKIP: slave chain died: $(tail -3 $WORK/slave.log)"; exit 77; }
ok "slave chain up (no master yet)"

# ---- start bridge + PLC: in-process pump via --ec-buses --------------------
"$BUILD/tether-plc-bridge" --image "$IMG" --map $SIM/map.txt \
    --simdir "$SIM" --hz 500 --skip-pdo all \
    --plc "$BUILD/tether-plc" --image "$IMG" \
         --package $WORK/ecfleet.tplc --ctl "$CTL" \
         --simdir "$SIM" --ec-map $SIM/map.txt \
         --ec-buses "$SIM/buses.json" --no-sandbox \
    >$WORK/bridge.log 2>&1 &
BRIDGE_PID=$!

# the bus must reach OP in-process — .state with inprocess:true appears
for i in $(seq 1 150); do
    [ -f "$SIM/.state" ] && grep -q '"inprocess":\s*true\|"inprocess": true' "$SIM/.state" 2>/dev/null && break
    sleep 0.2
done
if [ -f "$SIM/.state" ] && grep -q '"inprocess":\s*true\|"inprocess": true' "$SIM/.state"; then
    ok ".state artifact written by the in-process pump"
else
    bad ".state artifact missing/not inprocess"; tail -5 $WORK/bridge.log
fi
if grep -q "in OP on udp" $WORK/bridge.log $WORK/plc.log 2>/dev/null \
   || grep -rq "in OP on udp" $WORK/*.log 2>/dev/null; then
    ok "bus reached OP in-process"
else
    bad "bus never reached OP (see logs)"
fi

# positive proof: no external pump exists — the data path below can
# only be the PLC's own master thread
if pgrep -f "tplc-ec-pump" >/dev/null 2>&1; then
    bad "tplc-ec-pump process exists — test cannot prove the in-process path"
else
    ok "no tplc-ec-pump process exists"
fi

# ---- stimulus: slave inputs -> PLC -> slave outputs -------------------------
io_set "$SLAVE_IO" fleet.el1004.c1.di0 5   || true
io_set "$SLAVE_IO" fleet.el1004.c2.di0 12  || true
io_set "$SLAVE_IO" fleet.el3104.c1.ai0 100 || true
io_set "$SLAVE_IO" fleet.el3104.c1.ai1 50  || true

check_out() {
    if wait_io "$SLAVE_IO" "$1" "$2" 20; then ok "$1 == $2"; else bad "$1 == $2 (want $2)"; fi
}
check_out el2004.c1.do0 12    # do_c1 := di_c2
check_out el2004.c2.do0 5     # do_c2 := di_c1
check_out el4104.c1.ao0 200   # ai0*2
check_out el4104.c1.ao1 150   # ai1+100
check_out el4104.c1.ao3 -100  # -ai0

# reactivity round
io_set "$SLAVE_IO" fleet.el1004.c1.di0 12   || true
io_set "$SLAVE_IO" fleet.el1004.c2.di0 5    || true
io_set "$SLAVE_IO" fleet.el3104.c1.ai0 -50  || true
check_out el2004.c1.do0 5
check_out el2004.c2.do0 12
check_out el4104.c1.ao0 -100
check_out el4104.c1.ao3 50

# heartbeat freshness: the in-process pump rewrites .state roughly
# once per second — a stale file means the exchange thread is wedged
if command -v python3 >/dev/null; then
    python3 - "$SIM/.state" <<'PY' && ok ".state heartbeat fresh" || bad ".state heartbeat stale"
import json, sys, time
try:
    st = json.load(open(sys.argv[1]))
    age = time.time() * 1000 - st.get("ts", 0)
    sys.exit(0 if age < 3000 else 1)
except Exception:
    sys.exit(1)
PY
fi

# PLC must still be alive — the scan-stall regression killed it within
# seconds of a bus bring-up retry before the async ec manager existed
if kill -0 "$BRIDGE_PID" 2>/dev/null && ! grep -q "scan stall" $WORK/*.log 2>/dev/null; then
    ok "PLC alive — no scan stall through bring-up + exchange"
else
    bad "PLC died or scan-stalled"
fi

echo "----"
echo "inprocess_udp_e2e: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
