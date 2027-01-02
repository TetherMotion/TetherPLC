#!/usr/bin/env bash
# voe_e2e.sh — VoE (vendor-specific mailbox) e2e: TetherPLC as
# EtherCAT master against the emulated Beckhoff chain (Tether
# beckhoff_slave_chain over UDP).  tplc-ec-pump exposes ec.voe.*
# params; this script drives them two ways:
#
#   1. param level — tplc-io-cli set/get on ec.voe.{slave,vtype,req,
#      op,result,xfer,res}: echo (vtype 1), device info (vtype 2),
#      out-of-range slave error.
#   2. ST level — tc3_voe.st library + voe_case.st through
#      tether-plc-sim with TPLC_EC_IO pointed at the pump, exercising
#      FB_EcVoeEcho / FB_EcVoeDeviceInfo / FB_EcVoeTransact over the
#      tplc-ecvoe host service.
#
# Skips (77) when the Tether submodule/build, tplcc, or build tree
# is missing.
set -uo pipefail
cd "$(dirname "$0")/../.."

BUILD=${BUILD:-build}
TETHER_DIR=${TETHER_DIR:-Tether}
TETHER_BIN=${TETHER_BIN:-$TETHER_DIR/build/bin/beckhoff_slave_chain}
IMG=/tplc_ec_voe_e2e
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
"$TPLCC" build --library --name Tc3_Voe \
    compat/tc3/tc3_voe.st -o "$WORK/tc3_voe.tplc" >/dev/null 2>&1 \
    && ok "Tc3_Voe library" || { bad "Tc3_Voe library"; \
         echo "== $pass pass, $fail fail"; exit 1; }

"$TPLCC" build tests/ec/voe_case.st \
    --lib "$WORK/tc3_voe.tplc" \
    -o "$WORK/voe_case.tplc" >/dev/null 2>&1 \
    && ok "voe_case build with --lib" || { bad "voe_case build"; \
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
io_get() { $IOCLI "$PUMP_IO" get "$1" 2>/dev/null; }
io_set() { $IOCLI "$PUMP_IO" set "$1" "$2" >/dev/null 2>&1; }
io_setstr() { $IOCLI "$PUMP_IO" setstr "$1" "$2" >/dev/null 2>&1; }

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

# ---- stage 1: param-level VoE transact ------------------------------------
if io_get ec.voe.slave >/dev/null 2>&1; then
    ok "ec.voe.* params published"
else
    bad "ec.voe.* params published"; tail -10 $WORK/pump.log
fi

# echo: vendorType 1 returns the request payload unchanged
# (idx 3 = EL3104 — the fleet's mailbox-capable slaves are the
# EL3104/EL4104 nodes at indices 3,4,8,9; couplers/digital modules
# carry no mailbox SMs)
io_set ec.voe.slave 3 && io_set ec.voe.vtype 1 \
    && io_setstr ec.voe.req HI && io_set ec.voe.op 1
sleep 0.3
if [ "$(io_get ec.voe.result)" = "1" ] \
    && [ "$(io_get ec.voe.xfer)" = "2" ] \
    && [ "$(io_get ec.voe.res)" = "0x4849" ]; then
    ok "VoE echo transact (vtype 1): req 'HI' -> res 0x4849"
else
    bad "VoE echo transact"
    echo "  result=$(io_get ec.voe.result) xfer=$(io_get ec.voe.xfer) res=$(io_get ec.voe.res)"
fi

# device info: vendorType 2 returns the 80-byte DeviceInfo record
io_set ec.voe.vtype 2 && io_set ec.voe.op 1
sleep 0.3
RES=$(io_get ec.voe.res)
if [ "$(io_get ec.voe.result)" = "1" ] \
    && [ "$(io_get ec.voe.xfer)" = "80" ] \
    && echo "$RES" | grep -q "78563412"; then
    ok "VoE device info (vtype 2): 80-byte record, productCode 0x12345678"
else
    bad "VoE device info"; echo "  res=${RES:0:80}..."
fi

# out-of-range slave: exchange must fail cleanly (result=2)
io_set ec.voe.slave 99 && io_set ec.voe.vtype 1 && io_set ec.voe.op 1
sleep 0.3
if [ "$(io_get ec.voe.result)" = "2" ]; then
    ok "VoE bad slave rejected (result=2, code=$(io_get ec.voe.code))"
else
    bad "VoE bad slave rejected"; echo "  result=$(io_get ec.voe.result)"
fi
io_set ec.voe.slave 3

# ---- stage 2: ST-level over tplc-ecvoe --------------------------------------
{
    for i in $(seq 0 799); do
        t=$((i * 10000000))
        if [ "$i" -eq 799 ]; then
            echo "step $i time=$t in 0=00 expect 0=07000000"
        else
            echo "step $i time=$t in 0=00"
        fi
    done
} > "$WORK/voe.steps"

TPLC_EC_IO="tcp://127.0.0.1:$PUMP_IO" \
"$BUILD/tether-plc-sim" --image "$IMG" --package "$WORK/voe_case.tplc" \
    --steps "$WORK/voe.steps" --plc "$BUILD/tether-plc" \
    --ctl "$CTL" --settle-ms 800 >"$WORK/sim.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "all matched" "$WORK/sim.log"; then
    ok "sim replay over real EC mailbox: echo+deviceinfo+bad-slave"
else
    bad "sim replay over real EC mailbox"; tail -15 "$WORK/sim.log"
fi

echo "== $pass pass, $fail fail"
[ $fail -eq 0 ]
