#!/usr/bin/env bash
# EtherCAT fleet e2e: TetherPLC as EtherCAT master against the emulated
# Beckhoff chain (Tether beckhoff_slave_chain over a virtual interface).
# Validates stimuli on both Tether IO endpoints:
#
#   slave params (fleet.<key>.di/.ai) -> TxPDO -> master -> %I -> PLC
#   -> %Q -> RxPDO -> slave signals (fleet.<key>.do/.ao)
#
# Processes: beckhoff_slave_chain (Tether), tplc-ec-pump (master+pump
# +IO), tether-plc-bridge + tether-plc (PLC).  Skips (77) when the
# Tether submodule/build, tplcc, or build tree is missing.
#
# Transport: UDP by default.  Set EC_IFACE=<base> (e.g. veth-tplc-ec)
# to run the same scenario over raw L2 frames on a veth pair
# (<base>0 = slave end, <base>1 = master end); needs CAP_NET_ADMIN for
# the veth pair and CAP_NET_RAW on the binaries — via root, runec,
# 'sudo -n', or file caps (setcap); skips otherwise.
set -uo pipefail
cd "$(dirname "$0")/../.."

BUILD=${BUILD:-build}
TETHER_DIR=${TETHER_DIR:-Tether}
TETHER_BIN=${TETHER_BIN:-$TETHER_DIR/build/bin/beckhoff_slave_chain}
IMG=/tplc_ec_fleet_e2e
SHM=/dev/shm$IMG
WORK=$(mktemp -d)
CTL=$WORK/ctl.sock
SIM=$WORK/sim
EC_IFACE=${EC_IFACE:-}
VETH_SLAVE= VETH_MASTER=
PRIV=()
SLAVE_PID= PUMP_PID= BRIDGE_PID= PLC_PID=
IPBIN=

cleanup() {
    [ -n "$BRIDGE_PID" ] && kill "$BRIDGE_PID" 2>/dev/null
    [ -n "$PUMP_PID" ]   && kill "$PUMP_PID"   2>/dev/null
    [ -n "$SLAVE_PID" ]  && kill "$SLAVE_PID"  2>/dev/null
    [ -n "$PLC_PID" ]    && kill "$PLC_PID"    2>/dev/null
    sleep 0.3
    pkill -f "tplc-ec-pump.*$SIM" 2>/dev/null
    pkill -f "beckhoff_slave_chain.*--port $UDP_PORT" 2>/dev/null
    pkill -f "beckhoff_slave_chain.*--iface $VETH_SLAVE" 2>/dev/null
    [ -n "$VETH_SLAVE" ] && "${PRIV[@]:-env}" "$IPBIN" link del "$VETH_SLAVE" 2>/dev/null
    "$BUILD"/tplc-image unlink "$IMG" 2>/dev/null
    if [ -n "${KEEP_WORK:-}" ]; then
        echo "KEEP_WORK: artifacts left in $WORK"
    else
        rm -rf "$WORK"
    fi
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

# ---- raw-frame mode prerequisites -----------------------------------------
if [ -n "$EC_IFACE" ]; then
    IPBIN=$(command -v ip || true)
    [ -n "$IPBIN" ] || { echo "SKIP: EC_IFACE set but no ip(8)"; exit 77; }
    VETH_SLAVE="${EC_IFACE}0"; VETH_MASTER="${EC_IFACE}1"
    [ ${#VETH_SLAVE} -le 15 ] || { echo "SKIP: iface name too long"; exit 77; }
    # privilege wrapper: direct (root/setcap'd ip) || runec || sudo -n;
    # file-cap'd binaries cover the no-wrapper AF_PACKET case too.
    PRIV=()
    if ! "$IPBIN" link add "$VETH_SLAVE" type veth peer name "$VETH_MASTER" 2>/dev/null; then
        if command -v runec >/dev/null; then PRIV=(runec)
        elif sudo -n true 2>/dev/null; then PRIV=(sudo -n)
        else
            echo "SKIP: cannot create veth pair — CAP_NET_ADMIN needed."
            echo "Options: (a) install runec (github.com/ulikoehler/runec:"
            echo "  make && sudo make install) so this test self-elevates;"
            echo "  (b) run the test via sudo; (c) sudo setcap"
            echo "  cap_net_admin+ep $IPBIN"
            exit 77
        fi
        "${PRIV[@]:-env}" "$IPBIN" link del "$VETH_SLAVE" 2>/dev/null
        "${PRIV[@]:-env}" "$IPBIN" link del "$VETH_MASTER" 2>/dev/null
        if ! "${PRIV[@]}" "$IPBIN" link add "$VETH_SLAVE" type veth peer name "$VETH_MASTER"; then
            echo "SKIP: ${PRIV[*]} ip link add failed"; exit 77
        fi
    fi
    if ! "${PRIV[@]:-env}" "$IPBIN" link set "$VETH_SLAVE" up \
         || ! "${PRIV[@]:-env}" "$IPBIN" link set "$VETH_MASTER" up; then
        echo "SKIP: cannot bring veth pair up"; exit 77
    fi
    # raw-link binaries need CAP_NET_RAW — via PRIV/root, or file caps.
    if [ "$(id -u)" != 0 ] && [ ${#PRIV[@]} -eq 0 ]; then
        for b in "$TETHER_BIN" "$BUILD/tplc-ec-pump"; do
            getcap "$b" 2>/dev/null | grep -q cap_net_raw || {
                echo "SKIP: $b lacks cap_net_raw —"
                echo "  (a) install runec (github.com/ulikoehler/runec),"
                echo "  (b) run via sudo,"
                echo "  (c) sudo setcap cap_net_raw+ep $b"; exit 77
            }
        done
    fi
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
(cd compiler && cargo build -q -p tplcc 2>/dev/null) || true
TPLCC=${TPLCC:-./compiler/target/debug/tplcc}
[ -x "$TPLCC" ] || { echo "SKIP: no tplcc"; exit 77; }

# ---- ports ---------------------------------------------------------------
read -r UDP_PORT SLAVE_IO PUMP_IO <<<"$(python3 - <<'PY'
import socket
ports = []
for _ in range(3):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    ports.append(s.getsockname()[1])
    s.close()
print(*ports)
PY
)"

# ---- PLC program + map ----------------------------------------------------
# TetherPLC AT addresses are byte offsets (%I<byte>.<bit>).
# EL3104's real SII layout is 4 bytes/channel (2 status bytes + int16
# value), so analog inputs land at byte offsets 2/6/10/14 inside each
# 16-byte endpoint.  EL1004/EL2004 expose only their four real channel
# bits; the legacy upper padding bits are not part of the process image.
cat > $WORK/ecfleet.st <<'EOF'
PROGRAM EcFleet
VAR
    di_c1   AT %IB0   : BYTE;
    di_c2   AT %IB1   : BYTE;
    ai_c1_0 AT %IW4   : INT;
    ai_c1_1 AT %IW8   : INT;
    ai_c1_2 AT %IW12  : INT;
    ai_c1_3 AT %IW16  : INT;
    ai_c2_0 AT %IW20  : INT;
    ai_c2_1 AT %IW24  : INT;
    ai_c2_2 AT %IW28  : INT;
    ai_c2_3 AT %IW32  : INT;
    do_c1   AT %QB0   : BYTE;
    do_c2   AT %QB1   : BYTE;
    ao_c1_0 AT %QW2   : INT;
    ao_c1_1 AT %QW4   : INT;
    ao_c1_2 AT %QW6   : INT;
    ao_c1_3 AT %QW8   : INT;
    ao_c2_0 AT %QW10  : INT;
    ao_c2_1 AT %QW12  : INT;
    ao_c2_2 AT %QW14  : INT;
    ao_c2_3 AT %QW16  : INT;
END_VAR
do_c1 := di_c2;
do_c2 := di_c1;
ao_c1_0 := ai_c1_0 * 2;
ao_c1_1 := ai_c1_1 + 100;
ao_c1_2 := ai_c1_2 - ai_c1_3;
ao_c1_3 := 0 - ai_c1_0;
ao_c2_0 := ai_c2_0;
ao_c2_1 := ai_c2_1 + ai_c2_2;
ao_c2_2 := ai_c2_3 * 3;
ao_c2_3 := 7;
END_PROGRAM
EOF
cat > $WORK/map.txt <<'EOF'
# fleet TxPDO -> %I, %Q -> fleet RxPDO.  pdo= channels are validated
# against the pump's <simdir>/.bus catalog (TPLC_E_MAP_PDO) and resolve
# to the same <endpoint>.tx/.rx files the pump writes/reads.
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

$TPLCC build $WORK/ecfleet.st -o $WORK/ecfleet.tplc >/dev/null \
    || { echo "tplcc build failed"; exit 1; }

# ---- IO helpers ------------------------------------------------------------
IOCLI=$BUILD/tplc-io-cli
io_get() { $IOCLI "$1" get "$2" 2>/dev/null; }
io_set() { $IOCLI "$1" set "$2" "$3" >/dev/null 2>&1; }

# wait_io <io-port> <name> <expected> <timeout_s> — poll until match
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

# ---- start the fleet -------------------------------------------------------
# Pre-create the simdir as the invoking user: under raw mode the pump
# runs privileged (sudo/root) and would otherwise create sim/ itself —
# leaving it root-owned so the unprivileged bridge cannot write the
# .rx channel files (outputs then stay safe=zero forever).
mkdir -p "$SIM"
if [ -n "$EC_IFACE" ]; then
    echo "transport: raw L2 frames on $VETH_SLAVE <-> $VETH_MASTER"
    "${PRIV[@]}" "$TETHER_BIN" --iface "$VETH_SLAVE" --io-port "$SLAVE_IO" \
        --hz 1000 >$WORK/slave.log 2>&1 &
    SLAVE_PID=$!

    "${PRIV[@]}" "$BUILD/tplc-ec-pump" --iface "$VETH_MASTER" \
        --simdir "$SIM" --io-port "$PUMP_IO" --hz 500 \
        >$WORK/pump.log 2>&1 &
    PUMP_PID=$!
else
    "$TETHER_BIN" --port "$UDP_PORT" --io-port "$SLAVE_IO" --hz 1000 \
        >$WORK/slave.log 2>&1 &
    SLAVE_PID=$!

    "$BUILD/tplc-ec-pump" --peer 127.0.0.1 --port "$UDP_PORT" \
        --simdir "$SIM" --io-port "$PUMP_IO" --hz 500 \
        >$WORK/pump.log 2>&1 &
    PUMP_PID=$!
fi

# pump brings the bus up (discovery -> PREOP -> SAFEOP -> OP)
if ! wait_io "$PUMP_IO" link 1 30; then
    echo "FAIL: pump never reached OP"; tail -20 $WORK/pump.log; exit 1
fi
ok "fleet bring-up: 10 slaves in OP"

# ---- start the PLC ---------------------------------------------------------
"$BUILD/tether-plc-bridge" --image "$IMG" --map $WORK/map.txt \
    --simdir "$SIM" --hz 500 \
    --plc "$BUILD/tether-plc" --image "$IMG" \
         --package $WORK/ecfleet.tplc --ctl "$CTL" \
    >$WORK/bridge.log 2>&1 &
BRIDGE_PID=$!

# ---- stimulus round 1 ------------------------------------------------------
# slave-side inputs (Tether IO params on the slave instance)
io_set "$SLAVE_IO" fleet.el1004.c1.di0 5   || true
io_set "$SLAVE_IO" fleet.el1004.c2.di0 12  || true
io_set "$SLAVE_IO" fleet.el3104.c1.ai0 100 || true
io_set "$SLAVE_IO" fleet.el3104.c1.ai1 50  || true
io_set "$SLAVE_IO" fleet.el3104.c1.ai2 10  || true
io_set "$SLAVE_IO" fleet.el3104.c1.ai3 4   || true
io_set "$SLAVE_IO" fleet.el3104.c2.ai0 5   || true
io_set "$SLAVE_IO" fleet.el3104.c2.ai1 7   || true
io_set "$SLAVE_IO" fleet.el3104.c2.ai2 8   || true
io_set "$SLAVE_IO" fleet.el3104.c2.ai3 9   || true

# TetherPLC-side check: stimuli must be visible in the master's TxPDO
# view (proves the EtherCAT leg into the PLC's process image)
wait_io "$PUMP_IO" el1004.c1.di0 5 15 && ok "DI c1.0 -> master TxPDO" \
    || bad "DI c1.0 -> master TxPDO"
wait_io "$PUMP_IO" el3104.c1.ai0 100 15 && ok "AI c1.0 -> master TxPDO" \
    || bad "AI c1.0 -> master TxPDO"

# full chain: slave IO -> EtherCAT -> PLC -> EtherCAT -> slave IO
check_out() { # <slave-io-name> <expected>
    if wait_io "$SLAVE_IO" "$1" "$2" 20; then ok "$1 == $2"; else bad "$1 == $2"; fi
}
check_out el2004.c1.do0 12    # do_c1 := di_c2
check_out el2004.c2.do0 5     # do_c2 := di_c1
check_out el4104.c1.ao0 200   # ai0*2
check_out el4104.c1.ao1 150   # ai1+100
check_out el4104.c1.ao2 6     # ai2-ai3
check_out el4104.c1.ao3 -100  # -ai0
check_out el4104.c2.ao0 5     # ai0
check_out el4104.c2.ao1 15    # ai1+ai2
check_out el4104.c2.ao2 27    # ai3*3
check_out el4104.c2.ao3 7     # const

# master-side mirror: PLC outputs must sit in the master's RxPDO view
check_mout() {
    if wait_io "$PUMP_IO" "$1" "$2" 10; then ok "master $1 == $2"; else bad "master $1 == $2"; fi
}
check_mout el2004.c1.do0 12
check_mout el4104.c1.ao0 200
check_mout el4104.c2.ao3 7

# ---- stimulus round 2 (reactivity) ----------------------------------------
io_set "$SLAVE_IO" fleet.el1004.c1.di0 12   || true
io_set "$SLAVE_IO" fleet.el1004.c2.di0 5    || true
io_set "$SLAVE_IO" fleet.el3104.c1.ai0 -50  || true
check_out el2004.c1.do0 5     # swapped
check_out el2004.c2.do0 12
check_out el4104.c1.ao0 -100  # ai0*2
check_out el4104.c1.ao3 50    # -ai0

echo "----"
echo "ec_fleet_e2e: $pass passed, $fail failed"
if [ "$fail" -gt 0 ]; then
    for f in pump.log bridge.log slave.log; do
        [ -f "$WORK/$f" ] && { echo "===== $f (tail) ====="; tail -30 "$WORK/$f"; }
    done
fi
[ "$fail" -eq 0 ]
