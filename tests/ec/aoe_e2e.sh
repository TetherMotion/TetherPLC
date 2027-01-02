#!/usr/bin/env bash
# aoe_e2e.sh — AoE (Automation over EtherCAT / ADS-over-mailbox)
# e2e: TetherPLC as EtherCAT master against the emulated Beckhoff
# chain (Tether beckhoff_slave_chain over UDP).  tplc-ec-pump
# exposes ec.aoe.* params; this script drives them two ways:
#
#   1. param level — tplc-io-cli set/get on ec.aoe.{slave,cmd,req,
#      op,result,code,ams,invoke,xfer,res}: READ_DEVICE_INFO and
#      READ_STATE service transacts (empty request bodies — ADS
#      READ/WRITE bodies contain NUL bytes which cannot pass through
#      setstr's strlen-truncated argv, so the symbol data path is
#      exercised at ST level instead), plus bad-slave rejection.
#   2. ST level — tc3_aoe.st library + aoe_case.st through
#      tether-plc-sim with TPLC_EC_IO pointed at the pump, exercising
#      FB_EcAoeDeviceInfo / FB_EcAoeWrite / FB_EcAoeRead /
#      FB_EcAoeService over the tplc-ecaoe host service: an ADS
#      WRITE of a 16-byte pattern into the slave's "AoE.In" symbol
#      followed by an ADS READ verifying the bytes round-tripped.
#
# Skips (77) when the Tether submodule/build, tplcc, or build tree
# is missing.
set -uo pipefail
cd "$(dirname "$0")/../.."

BUILD=${BUILD:-build}
TETHER_DIR=${TETHER_DIR:-Tether}
TETHER_BIN=${TETHER_BIN:-$TETHER_DIR/build/bin/beckhoff_slave_chain}
IMG=/tplc_ec_aoe_e2e
SHM=/dev/shm$IMG
WORK=$(mktemp -d)
CTL=$WORK/ctl.sock
SLAVE_PID= PUMP_PID=

cleanup() {
    [ -n "$PUMP_PID" ]  && kill "$PUMP_PID"  2>/dev/null
    [ -n "$SLAVE_PID" ] && kill "$SLAVE_PID" 2>/dev/null
    sleep 0.3
    pkill -f "tplc-ec-pump.*$WORK" 2>/dev/null
    pkill -f "beckhoff_slave_chain.*--port $UDP_PORT" 2>/dev/null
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
[ -x "$BUILD/tether-plc-sim" ] || { echo "SKIP: no build tree"; exit 77; }
command -v python3 >/dev/null || { echo "SKIP: no python3"; exit 77; }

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

# ---- build the ST side ----------------------------------------------------
"$TPLCC" build --library --name Tc3_Aoe \
    compat/tc3/tc3_aoe.st -o "$WORK/tc3_aoe.tplc" >/dev/null 2>&1 \
    && ok "Tc3_Aoe library" || { bad "Tc3_Aoe library"; \
         echo "== $pass pass, $fail fail"; exit 1; }

"$TPLCC" build tests/ec/aoe_case.st \
    --lib "$WORK/tc3_aoe.tplc" \
    -o "$WORK/aoe_case.tplc" >/dev/null 2>&1 \
    && ok "aoe_case build with --lib" || { bad "aoe_case build"; \
         echo "== $pass pass, $fail fail"; exit 1; }

# ---- start the fleet -------------------------------------------------------
mkdir -p "$WORK/sim"
"$TETHER_BIN" --port "$UDP_PORT" --io-port "$SLAVE_IO" --hz 1000 \
    >$WORK/slave.log 2>&1 &
SLAVE_PID=$!

"$BUILD/tplc-ec-pump" --peer 127.0.0.1 --port "$UDP_PORT" \
    --simdir "$WORK/sim" --io-port "$PUMP_IO" --hz 500 \
    >$WORK/pump.log 2>&1 &
PUMP_PID=$!

IOCLI=$BUILD/tplc-io-cli
SIOCLI=$BUILD/tplc-io-cli   # same binary, slave endpoint
io_get()  { $IOCLI "$PUMP_IO"  get "$1" 2>/dev/null; }
io_set()  { $IOCLI "$PUMP_IO"  set "$1" "$2" >/dev/null 2>&1; }
sio_get() { $SIOCLI "$SLAVE_IO" get "$1" 2>/dev/null; }

wait_io() {
    local name=$1 want=$2 tmo=${3:-15} i got
    for ((i = 0; i < tmo * 10; i++)); do
        got=$(io_get "$name")
        [ "$got" = "$want" ] && return 0
        sleep 0.1
    done
    echo "  timeout: $name = '${got:-?}' want $want"
    return 1
}

# pump brings the bus up (discovery -> PREOP -> SAFEOP -> OP)
if ! wait_io link 1 30; then
    echo "FAIL: pump never reached OP"; tail -20 $WORK/pump.log
    echo "== $pass pass, $fail fail"; exit 1
fi
ok "fleet bring-up: slaves in OP"

# ---- stage 1: param-level AoE ----------------------------------------------
if io_get ec.aoe.slave >/dev/null 2>&1; then
    ok "ec.aoe.* params published"
else
    bad "ec.aoe.* params published"; tail -10 $WORK/pump.log
fi

# idx 3 = EL3104 — the fleet's mailbox-capable slaves are the
# EL3104/EL4104 nodes at indices 3,4,8,9; couplers/digital modules
# carry no mailbox SMs.  fleet.aoe4.* is the same node.

# READ_DEVICE_INFO (cmd 1): empty request -> 24-byte reply body =
# adsError u32 (0) + {major=1, minor=0, build=1 u16, "EtherCAT Slave"}
io_set ec.aoe.slave 3 && io_set ec.aoe.cmd 1 && io_set ec.aoe.op 1
sleep 0.4
RES=$(io_get ec.aoe.res)
if [ "$(io_get ec.aoe.result)" = "1" ] \
    && [ "$(io_get ec.aoe.ams)" = "0" ] \
    && [ "$(io_get ec.aoe.xfer)" = "24" ] \
    && echo "$RES" | grep -q "457468657243415420536c617665"; then
    ok "AoE READ_DEVICE_INFO (cmd 1): 'EtherCAT Slave', xfer=24"
else
    bad "AoE READ_DEVICE_INFO"; echo "  result=$(io_get ec.aoe.result) ams=$(io_get ec.aoe.ams) xfer=$(io_get ec.aoe.xfer) res=${RES:0:80}"
fi

# READ_STATE (cmd 4): empty request -> 8-byte reply = adsError u32 +
# adsState u16 (=5 RUN) + deviceState u16
io_set ec.aoe.cmd 4 && io_set ec.aoe.op 1
sleep 0.4
RES=$(io_get ec.aoe.res)
if [ "$(io_get ec.aoe.result)" = "1" ] \
    && [ "$(io_get ec.aoe.xfer)" = "8" ] \
    && echo "$RES" | grep -q "^0x0000000005"; then
    ok "AoE READ_STATE (cmd 4): adsState=5 (RUN), xfer=8"
else
    bad "AoE READ_STATE"; echo "  result=$(io_get ec.aoe.result) xfer=$(io_get ec.aoe.xfer) res=$RES"
fi

# invokeId must be nonzero and increment per transact
INV1=$(io_get ec.aoe.invoke)
io_set ec.aoe.cmd 1 && io_set ec.aoe.op 1
sleep 0.4
INV2=$(io_get ec.aoe.invoke)
if [ "${INV1:-0}" != "0" ] && [ "${INV2:-0}" != "$INV1" ]; then
    ok "AoE invokeId increments ($INV1 -> $INV2)"
else
    bad "AoE invokeId"; echo "  invoke=$INV1 -> $INV2"
fi

# out-of-range slave: transact must fail cleanly (result=2)
io_set ec.aoe.slave 99 && io_set ec.aoe.cmd 1 && io_set ec.aoe.op 1
sleep 0.4
if [ "$(io_get ec.aoe.result)" = "2" ]; then
    ok "AoE bad slave rejected (result=2, code=$(io_get ec.aoe.code))"
else
    bad "AoE bad slave rejected"; echo "  result=$(io_get ec.aoe.result)"
fi
io_set ec.aoe.slave 3

# ---- stage 2: ST-level over tplc-ecaoe --------------------------------------
{
    for i in $(seq 0 799); do
        t=$((i * 10000000))
        if [ "$i" -eq 799 ]; then
            echo "step $i time=$t in 0=00 expect 0=0f000000"
        else
            echo "step $i time=$t in 0=00"
        fi
    done
} > "$WORK/aoe.steps"

TPLC_EC_IO="tcp://127.0.0.1:$PUMP_IO" \
"$BUILD/tether-plc-sim" --image "$IMG" --package "$WORK/aoe_case.tplc" \
    --steps "$WORK/aoe.steps" --plc "$BUILD/tether-plc" \
    --ctl "$CTL" --settle-ms 800 >"$WORK/sim.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "all matched" "$WORK/sim.log"; then
    ok "sim replay over real EC mailbox: devinfo+write+read+bad-slave"
else
    bad "sim replay over real EC mailbox"; tail -15 "$WORK/sim.log"
fi

echo "== $pass pass, $fail fail"
[ $fail -eq 0 ]
