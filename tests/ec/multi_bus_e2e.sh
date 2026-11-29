#!/usr/bin/env bash
# Multi-bus EtherCAT e2e: one PLC project spanning TWO EtherCAT
# segments, each with its own tplc-ec-pump child and per-bus simdir.
#
#   root bus   : beckhoff_slave_chain @ UDP_PORT_A -> pump -> $SIM/
#                endpoints unqualified (pdo=el1004.c1)
#   named bus  : beckhoff_slave_chain @ UDP_PORT_B -> pump -> $SIM/cell1/
#                endpoints qualified   (pdo=cell1/el1004.c1)
#
# The PLC copies each bus's DI to the OTHER bus's DO, so a correct
# result proves data flowed across both pumps and the bridge resolved
# bus-qualified pdo= channels through load_bus_catalog.
#
# Skips (77) when the Tether submodule/build, tplcc, or build tree
# is missing. UDP only — the transport is orthogonal to bus namespacing
# (raw multi-NIC is the same simdir layout on --iface).
set -uo pipefail
cd "$(dirname "$0")/../.."

BUILD=${BUILD:-build}
TETHER_DIR=${TETHER_DIR:-Tether}
TETHER_BIN=${TETHER_BIN:-$TETHER_DIR/build/bin/beckhoff_slave_chain}
IMG=/tplc_ec_multibus_e2e
SHM=/dev/shm$IMG
WORK=$(mktemp -d)
CTL=$WORK/ctl.sock
SIM=$WORK/sim
PUMP1_IO= PUMP2_IO= SLAVE1_IO= SLAVE2_IO=
SLAVE1_PID= SLAVE2_PID= PUMP1_PID= PUMP2_PID= BRIDGE_PID= PLC_PID=

cleanup() {
    [ -n "$BRIDGE_PID" ] && kill "$BRIDGE_PID" 2>/dev/null
    [ -n "$PUMP1_PID" ]  && kill "$PUMP1_PID"  2>/dev/null
    [ -n "$PUMP2_PID" ]  && kill "$PUMP2_PID"  2>/dev/null
    [ -n "$SLAVE1_PID" ] && kill "$SLAVE1_PID" 2>/dev/null
    [ -n "$SLAVE2_PID" ] && kill "$SLAVE2_PID" 2>/dev/null
    [ -n "$PLC_PID" ]    && kill "$PLC_PID"    2>/dev/null
    sleep 0.3
    pkill -f "tplc-ec-pump.*$SIM" 2>/dev/null
    pkill -f "beckhoff_slave_chain.*--port $UDP_PORT_A" 2>/dev/null
    pkill -f "beckhoff_slave_chain.*--port $UDP_PORT_B" 2>/dev/null
    "$BUILD"/tplc-image unlink "$IMG" 2>/dev/null
    rm -rf "$WORK"
}
trap cleanup EXIT

pass=0; fail=0
ok()  { pass=$((pass+1)); echo "PASS $1"; }
bad() { fail=$((fail+1)); echo "FAIL $1"; }

# ---- prerequisites -------------------------------------------------------
[ -x "$TETHER_BIN" ] || { echo "SKIP: no $TETHER_BIN (build Tether)"; exit 77; }
[ -x "$BUILD/tplc-ec-pump" ] || { echo "SKIP: no tplc-ec-pump"; exit 77; }
[ -x "$BUILD/tplc-io-cli" ]   || { echo "SKIP: no tplc-io-cli"; exit 77; }
[ -x "$BUILD/tether-plc-bridge" ] || { echo "SKIP: no build tree"; exit 77; }
command -v python3 >/dev/null || { echo "SKIP: no python3"; exit 77; }
TPLCC=${TPLCC:-./compiler/target/debug/tplcc}
[ -x "$TPLCC" ] || { echo "SKIP: no tplcc"; exit 77; }

# ---- ports ---------------------------------------------------------------
read -r UDP_PORT_A UDP_PORT_B SLAVE1_IO SLAVE2_IO PUMP1_IO PUMP2_IO \
    <<<"$(python3 - <<'PY'
import socket
ports = []
for _ in range(6):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    ports.append(s.getsockname()[1])
    s.close()
print(*ports)
PY
)"

# ---- PLC program + map ----------------------------------------------------
# root bus DI -> %IB0, cell1 bus DI -> %IB1; outputs cross the buses:
#   %QB0 -> root  el2004.c1  := cell1 DI   (cell->root direction)
#   %QB1 -> cell1 el2004.c1  := root DI * cell1 DI (both directions)
cat > $WORK/multibus.st <<'EOF'
PROGRAM MultiBus
VAR
    di_root  AT %IB0 : BYTE;
    di_cell  AT %IB1 : BYTE;
    do_root  AT %QB0 : BYTE;
    do_cell  AT %QB1 : BYTE;
END_VAR
do_root := di_cell;
do_cell := di_root * di_cell;
END_PROGRAM
EOF
cat > $WORK/map.txt <<'EOF'
# two EtherCAT buses in one map: unqualified pdo= hits the root bus,
# <bus>/<endpoint> hits the named bus's per-bus simdir catalog.
image in 2 out 2
in  off=0 size=1 pdo=el1004.c1
in  off=1 size=1 pdo=cell1/el1004.c1
out off=0 size=1 pdo=el2004.c1 safe=zero
out off=1 size=1 pdo=cell1/el2004.c1 safe=zero
EOF

$TPLCC build $WORK/multibus.st -o $WORK/multibus.tplc >/dev/null \
    || { echo "tplcc build failed"; exit 1; }

# ---- IO helpers ------------------------------------------------------------
IOCLI=$BUILD/tplc-io-cli
io_get() { $IOCLI "$1" get "$2" 2>/dev/null; }
io_set() { $IOCLI "$1" set "$2" "$3" >/dev/null 2>&1; }

wait_io() {
    local port=$1 name=$2 want=$3 tmo=${4:-15} i got
    for ((i = 0; i < tmo * 10; i++)); do
        got=$(io_get "$port" "$name")
        [ "$got" = "$want" ] && return 0
        sleep 0.1
    done
    echo "  timeout: $name = '${got:-?}' want $want"
    return 1
}

# ---- start both fleets -----------------------------------------------------
"$TETHER_BIN" --port "$UDP_PORT_A" --io-port "$SLAVE1_IO" --hz 1000 \
    >$WORK/slave1.log 2>&1 &
SLAVE1_PID=$!
"$TETHER_BIN" --port "$UDP_PORT_B" --io-port "$SLAVE2_IO" --hz 1000 \
    >$WORK/slave2.log 2>&1 &
SLAVE2_PID=$!

# pump 1 -> root bus simdir; pump 2 -> named-bus subdir
"$BUILD/tplc-ec-pump" --peer 127.0.0.1 --port "$UDP_PORT_A" \
    --simdir "$SIM" --io-port "$PUMP1_IO" --hz 500 \
    >$WORK/pump1.log 2>&1 &
PUMP1_PID=$!
"$BUILD/tplc-ec-pump" --peer 127.0.0.1 --port "$UDP_PORT_B" \
    --simdir "$SIM/cell1" --io-port "$PUMP2_IO" --hz 500 \
    >$WORK/pump2.log 2>&1 &
PUMP2_PID=$!

# ---- wait for bring-up + artifacts -----------------------------------------
if ! wait_io "$PUMP1_IO" link 1 30; then
    echo "FAIL: root pump never reached OP"; tail -20 $WORK/pump1.log; exit 1
fi
if ! wait_io "$PUMP2_IO" link 1 30; then
    echo "FAIL: cell1 pump never reached OP"; tail -20 $WORK/pump2.log; exit 1
fi
ok "both fleets in OP"

# per-bus artifacts: root .bus unprefixed, cell1/.bus qualified by dir
[ -s "$SIM/.bus" ] || { echo "FAIL: no root .bus"; exit 1; }
[ -s "$SIM/cell1/.bus" ] || { echo "FAIL: no cell1/.bus"; exit 1; }
grep -q "el1004.c1" "$SIM/.bus" || { echo "FAIL: root .bus lacks el1004.c1"; exit 1; }
grep -q "el1004.c1" "$SIM/cell1/.bus" || { echo "FAIL: cell1/.bus lacks el1004.c1"; exit 1; }
# endpoint files appear per bus as the pumps exchange PDOs
for i in $(seq 1 100); do
    [ -f "$SIM/el1004.c1.tx" ] && [ -f "$SIM/cell1/el1004.c1.tx" ] && break
    sleep 0.1
done
[ -f "$SIM/el1004.c1.tx" ] || { echo "FAIL: no root endpoint file"; exit 1; }
[ -f "$SIM/cell1/el1004.c1.tx" ] || { echo "FAIL: no cell1 endpoint file"; exit 1; }
ok "per-bus .bus catalogs + endpoint files"

# ---- start the PLC ---------------------------------------------------------
"$BUILD/tether-plc-bridge" --image "$IMG" --map $WORK/map.txt \
    --simdir "$SIM" --hz 500 \
    --plc "$BUILD/tether-plc" --image "$IMG" \
         --package $WORK/multibus.tplc --ctl "$CTL" \
    >$WORK/bridge.log 2>&1 &
BRIDGE_PID=$!

# bridge must accept pdo=cell1/... — a catalog miss exits immediately
sleep 2
if ! kill -0 "$BRIDGE_PID" 2>/dev/null; then
    echo "FAIL: bridge exited — qualified pdo= rejected?"; cat $WORK/bridge.log; exit 1
fi
if grep -q "TPLC_E_MAP_PDO\|map:" $WORK/bridge.log; then
    echo "FAIL: map violations"; cat $WORK/bridge.log; exit 1
fi
ok "bridge accepted bus-qualified pdo= channels"

# ---- cross-bus stimulus ----------------------------------------------------
# settle, then: root DI=1, cell1 DI=0 -> root DO mirrors cell (0),
# cell DO = root*cell = 0
io_set "$SLAVE1_IO" fleet.el1004.c1.di0 1 || true
io_set "$SLAVE2_IO" fleet.el1004.c1.di0 0 || true
sleep 1
if wait_io "$SLAVE1_IO" fleet.el2004.c1.do0 0 10 && \
   wait_io "$SLAVE2_IO" fleet.el2004.c1.do0 0 10; then
    ok "idle: both DOs 0"
else
    bad "idle DOs not 0"; fi

# cell1 DI=1 -> root DO (on bus A) must follow it: cell->root works
io_set "$SLAVE2_IO" fleet.el1004.c1.di0 1 || true
if wait_io "$SLAVE1_IO" fleet.el2004.c1.do0 1 10; then
    ok "cell1 DI reached root bus DO"
else
    bad "cell1 DI did not reach root DO"; fi
# and cell DO = root(1)*cell(1) = 1
if wait_io "$SLAVE2_IO" fleet.el2004.c1.do0 1 10; then
    ok "root+cell DI product reached cell1 DO"
else
    bad "cell1 DO wrong"; fi

# root DI=0 -> cell DO must drop to 0 (root->cell direction)
io_set "$SLAVE1_IO" fleet.el1004.c1.di0 0 || true
if wait_io "$SLAVE2_IO" fleet.el2004.c1.do0 0 10; then
    ok "root DI drop propagated to cell1 DO"
else
    bad "root DI drop did not propagate"; fi
# root DO still mirrors cell DI (=1)
if wait_io "$SLAVE1_IO" fleet.el2004.c1.do0 1 10; then
    ok "cell1 DI still mirrored on root DO"
else
    bad "root DO mirror lost"; fi

echo "== $pass pass, $fail fail"
[ "$fail" -eq 0 ]
