#!/usr/bin/env bash
# eoe_e2e.sh — EoE (Ethernet over EtherCAT) e2e: TetherPLC as
# EtherCAT master against the emulated Beckhoff chain (Tether
# beckhoff_slave_chain over UDP).  tplc-ec-pump exposes ec.eoe.*
# params; this script drives them three ways:
#
#   1. param level — tplc-io-cli set/get on ec.eoe.{slave,cmd,port,
#      req,frame,op,result,code,xfer,sres,res,rxcount,rxlen,rxframe}:
#      GET_IP service, SET_IP service, master->slave frame TX
#      (verified via fleet.eoe4.rx on the slave endpoint), and
#      slave->master frame RX (fleet.eoe4.tx injection reassembled
#      by the pump).
#   2. ST level — tc3_eoe.st library + eoe_case.st through
#      tether-plc-sim with TPLC_EC_IO pointed at the pump, exercising
#      FB_EcEoeGetIp / FB_EcEoeTx / FB_EcEoeService over the
#      tplc-ec-eoe host service.
#
# Skips (77) when the Tether submodule/build, tplcc, or build tree
# is missing.
set -uo pipefail
cd "$(dirname "$0")/../.."

BUILD=${BUILD:-build}
TETHER_DIR=${TETHER_DIR:-Tether}
TETHER_BIN=${TETHER_BIN:-$TETHER_DIR/build/bin/beckhoff_slave_chain}
IMG=/tplc_ec_eoe_e2e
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
"$TPLCC" build --library --name Tc3_Eoe \
    compat/tc3/tc3_eoe.st -o "$WORK/tc3_eoe.tplc" >/dev/null 2>&1 \
    && ok "Tc3_Eoe library" || { bad "Tc3_Eoe library"; \
         echo "== $pass pass, $fail fail"; exit 1; }

"$TPLCC" build tests/ec/eoe_case.st \
    --lib "$WORK/tc3_eoe.tplc" \
    -o "$WORK/eoe_case.tplc" >/dev/null 2>&1 \
    && ok "eoe_case build with --lib" || { bad "eoe_case build"; \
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
io_setstr(){ $IOCLI "$PUMP_IO"  setstr "$1" "$2" >/dev/null 2>&1; }
sio_get() { $SIOCLI "$SLAVE_IO" get "$1" 2>/dev/null; }
sio_setstr(){ $SIOCLI "$SLAVE_IO" setstr "$1" "$2" >/dev/null 2>&1; }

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

# ---- stage 1: param-level EoE ----------------------------------------------
if io_get ec.eoe.slave >/dev/null 2>&1; then
    ok "ec.eoe.* params published"
else
    bad "ec.eoe.* params published"; tail -10 $WORK/pump.log
fi

# GET_IP service (cmd 6): flags 0x3F + MAC + default IP params
# idx 3 = EL3104 — the fleet's mailbox-capable slaves are the
# EL3104/EL4104 nodes at indices 3,4,8,9; couplers/digital modules
# carry no mailbox SMs.  fleet.eoe4.* is the same node.
io_set ec.eoe.slave 3 && io_set ec.eoe.cmd 6 && io_set ec.eoe.port 0 \
    && io_set ec.eoe.op 1
sleep 0.3
RES=$(io_get ec.eoe.res)
if [ "$(io_get ec.eoe.result)" = "1" ] \
    && [ "$(io_get ec.eoe.sres)" = "0" ] \
    && [ "$(io_get ec.eoe.xfer)" = "55" ] \
    && echo "$RES" | grep -q "3f0001020304056401a8c0"; then
    ok "EoE GET_IP (cmd 6): flags=0x3F, MAC 00:01:02:03:04:05, IP 192.168.1.100"
else
    bad "EoE GET_IP"; echo "  result=$(io_get ec.eoe.result) sres=$(io_get ec.eoe.sres) xfer=$(io_get ec.eoe.xfer) res=${RES:0:60}"
fi

# SET_IP service (cmd 2): flags 0x02 (IP only) + {11,22,33,44}
io_set ec.eoe.cmd 2 \
    && io_setstr ec.eoe.req $'\x02\x0b\x16\x21\x2c' \
    && io_set ec.eoe.op 1
sleep 0.3
if [ "$(io_get ec.eoe.result)" = "1" ] \
    && [ "$(io_get ec.eoe.sres)" = "0" ]; then
    ok "EoE SET_IP (cmd 2): IP -> 11.22.33.44, result ok"
else
    bad "EoE SET_IP"; echo "  result=$(io_get ec.eoe.result) sres=$(io_get ec.eoe.sres) code=$(io_get ec.eoe.code)"
fi

# GET_IP again: IP field must now read back {11,22,33,44} = 0b16212c
io_set ec.eoe.cmd 6 && io_set ec.eoe.op 1
sleep 0.3
RES=$(io_get ec.eoe.res)
if echo "$RES" | grep -q "0b16212c"; then
    ok "EoE GET_IP readback: IP field = 11.22.33.44"
else
    bad "EoE GET_IP readback"; echo "  res=${RES:0:60}"
fi

# restore the factory IP so stage 2's GET_IP sees the defaults again
io_set ec.eoe.cmd 2 \
    && io_setstr ec.eoe.req $'\x02\x64\x01\xa8\xc0' \
    && io_set ec.eoe.op 1
sleep 0.3

# master->slave frame TX (op 2): the fleet mailbox is 128B, so a
# fragment carries at most 118B payload and non-final fragments snap
# to the 32B quantum (96B).  A 200-byte frame -> 96+104 = 2 fragments;
# slave-side fleet.eoe4.rx must increment once reassembled.
RX_BEFORE=$(sio_get fleet.eoe4.rx)
RX_BEFORE=${RX_BEFORE:-0}
FRAME200=$(python3 -c "print('EoE-TX-' + 'A'*193, end='')")
io_setstr ec.eoe.frame "$FRAME200" && io_set ec.eoe.op 2
sleep 0.3
if [ "$(io_get ec.eoe.result)" = "1" ] \
    && [ "$(io_get ec.eoe.xfer)" = "2" ]; then
    ok "EoE TX frame (op 2): 200B -> 2 fragments"
else
    bad "EoE TX frame"; echo "  result=$(io_get ec.eoe.result) xfer=$(io_get ec.eoe.xfer) code=$(io_get ec.eoe.code)"
fi
# slave reassembles at its 1 kHz tick — poll the counter
TXOK=0
for i in $(seq 1 30); do
    RX_NOW=$(sio_get fleet.eoe4.rx)
    RX_NOW=${RX_NOW:-0}
    if [ "$RX_NOW" != "$RX_BEFORE" ] && [ -n "$RX_NOW" ]; then TXOK=1; break; fi
    sleep 0.1
done
if [ "$TXOK" = "1" ]; then
    ok "EoE TX delivered: slave reassembled frame (fleet.eoe4.rx=$RX_NOW)"
else
    bad "EoE TX delivery"; echo "  fleet.eoe4.rx=$RX_NOW want >$RX_BEFORE"
fi

# slave->master frame RX (op 3): inject a frame on the slave's
# fleet.eoe4.tx param; the slave fragments it onto SM1 and the pump
# reassembles.  Poll op=3 until rxcount increments.
RXFRAME=$(python3 -c "print('EoE-RX-FRAME-' + 'B'*47, end='')")
# 60 bytes total
RXCOUNT_BEFORE=$(io_get ec.eoe.rxcount)
RXCOUNT_BEFORE=${RXCOUNT_BEFORE:-0}
sio_setstr fleet.eoe4.tx "$RXFRAME"
RXOK=0
for i in $(seq 1 60); do
    io_set ec.eoe.op 3 >/dev/null 2>&1
    sleep 0.1
    RXNOW=$(io_get ec.eoe.rxcount)
    RXNOW=${RXNOW:-0}
    if [ "$RXNOW" != "$RXCOUNT_BEFORE" ] && [ "$RXNOW" != "0" ]; then
        RXOK=1; break
    fi
done
if [ "$RXOK" = "1" ]; then
    GOT=$(io_get ec.eoe.rxframe)
    WANTHEX=$(printf '%s' "$RXFRAME" | od -An -v -tx1 | tr -d ' \n')
    if [ "$GOT" = "0x$WANTHEX" ] && [ "$(io_get ec.eoe.rxlen)" = "60" ]; then
        ok "EoE RX frame (op 3): slave->master 60B frame reassembled"
    else
        bad "EoE RX frame content"; echo "  got=${GOT:0:80}... want=0x${WANTHEX:0:80}..."
    fi
else
    bad "EoE RX frame"; echo "  rxcount=$RXNOW rxfail=$(io_get ec.eoe.rxfail)"
fi

# out-of-range slave: service op must fail cleanly (result=2)
io_set ec.eoe.slave 99 && io_set ec.eoe.cmd 6 && io_set ec.eoe.op 1
sleep 0.3
if [ "$(io_get ec.eoe.result)" = "2" ]; then
    ok "EoE bad slave rejected (result=2, code=$(io_get ec.eoe.code))"
else
    bad "EoE bad slave rejected"; echo "  result=$(io_get ec.eoe.result)"
fi
io_set ec.eoe.slave 3

# ---- stage 2: ST-level over tplc-ec-eoe --------------------------------------
{
    for i in $(seq 0 799); do
        t=$((i * 10000000))
        if [ "$i" -eq 799 ]; then
            echo "step $i time=$t in 0=00 expect 0=07000000"
        else
            echo "step $i time=$t in 0=00"
        fi
    done
} > "$WORK/eoe.steps"

TPLC_EC_IO="tcp://127.0.0.1:$PUMP_IO" \
"$BUILD/tether-plc-sim" --image "$IMG" --package "$WORK/eoe_case.tplc" \
    --steps "$WORK/eoe.steps" --plc "$BUILD/tether-plc" \
    --ctl "$CTL" --settle-ms 800 >"$WORK/sim.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "all matched" "$WORK/sim.log"; then
    ok "sim replay over real EC mailbox: getip+tx+bad-slave"
else
    bad "sim replay over real EC mailbox"; tail -15 "$WORK/sim.log"
fi

echo "== $pass pass, $fail fail"
[ $fail -eq 0 ]
