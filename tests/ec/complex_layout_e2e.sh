#!/usr/bin/env bash
# complex_layout_e2e — validates bit-exact SII PDO layouts beyond the
# legacy eight-terminal subset:
#   EL1859: combined input/output terminal on SM0/SM1
#   EL2809: 16-channel output terminal split across two Rx SMs
#   EL3104: status+value analog-input layout on SM3
#   ELM7211-9019: multi-region Tx/Rx process image on SM2/3/6/7
set -u
cd "$(dirname "$0")/../.."
pass=0; fail=0
ok()  { echo "PASS $1"; pass=$((pass+1)); }
bad() { echo "FAIL $1"; fail=$((fail+1)); }
[ -f "${TETHER_DIR:-Tether}/include/tether/ethercat/BeckhoffFleet.hpp" ] || TETHER_DIR=/home/uli/dev/Tether
TETHER_DIR="${TETHER_DIR:-/home/uli/dev/Tether}"
SLAVE_BIN="$TETHER_DIR/build/bin/beckhoff_slave_chain"
PUMP_BIN="${BUILD:-build}/tplc-ec-pump"
IOCLI="${BUILD:-build}/tplc-io-cli"
for x in "$SLAVE_BIN" "$PUMP_BIN" "$IOCLI"; do
    [ -x "$x" ] || { echo "SKIP missing $x"; exit 77; }
done

WORK=$(mktemp -d)
SLAVE_PID=; PUMP_PID=
cleanup() {
    [ -n "$PUMP_PID" ] && kill "$PUMP_PID" 2>/dev/null
    [ -n "$SLAVE_PID" ] && kill "$SLAVE_PID" 2>/dev/null
    [ -z "${KEEP_WORK:-}" ] && rm -rf "$WORK"
}
trap cleanup EXIT

cat >"$WORK/fleet.txt" <<'EOF2'
EK1100
EL1859
EL2809
EL3104
ELM7211-9019
EOF2

PORT=$((43000 + RANDOM % 2000))
SIO=$((PORT + 1))
"$SLAVE_BIN" --port "$PORT" --io-port "$SIO" --fleet "$WORK/fleet.txt" \
    --hz 1000 >"$WORK/slave.log" 2>&1 & SLAVE_PID=$!
sleep 0.5
"$PUMP_BIN" --peer 127.0.0.1 --port "$PORT" --fleet "$WORK/fleet.txt" \
    --simdir "$WORK/sim" --io-port 0 --hz 100 --time 6 \
    >"$WORK/pump.log" 2>&1 & PUMP_PID=$!

# Wait for OP before injecting output endpoint images.
for _ in $(seq 1 40); do
    grep -q 'in OP using bit-exact' "$WORK/pump.log" 2>/dev/null && break
    sleep 0.1
done
# EL1859 has one output byte on SM0; EL2809 has sixteen outputs split as
# SM0 byte0 / SM1 byte1.  These endpoint bytes cross both regions.
printf '\xa5' >"$WORK/sim/el1859.c1.rx"
printf '\x5a\xc3' >"$WORK/sim/el2809.c1.rx"
"$IOCLI" "$SIO" set fleet.el3104.c1.ai0 100 >/dev/null 2>&1 || true

# Exercise the ELM7211 DS402 behavior through the bit-exact endpoint
# image: controlword at rx byte 0, target position at rx byte 2.  The
# controlword must walk the real 6 -> 7 -> 15 enable sequence; writing
# 15 directly is correctly rejected by the DS402 state machine.
python3 - "$WORK/sim/elm7211.c1.rx" <<'PYDRV'
import sys, time
path = sys.argv[1]
def write_ctrl(cw):
    rx = bytearray(16)
    rx[0:2] = cw.to_bytes(2, 'little')
    rx[2:6] = (1000).to_bytes(4, 'little', signed=True)
    open(path, 'wb').write(rx)
for cw in (0x0006, 0x0007, 0x000f):
    write_ctrl(cw)
    time.sleep(0.18)
time.sleep(0.65)
PYDRV

axis_pos=$("$IOCLI" "$SIO" get fleet.elm7211.c1.axis.position 2>/dev/null | awk '{print $NF}')
[ -n "$axis_pos" ] && ok "DS402 axis control surface exposed"     || bad "DS402 axis control surface exposed"
sleep 0.2

v=$("$IOCLI" "$SIO" get fleet.el1859.c1.do0 2>/dev/null | awk '{print $NF}')
[ "$v" = 165 ] && ok "EL1859 output byte via SM0" || bad "EL1859 output byte via SM0 ($v)"
v0=$("$IOCLI" "$SIO" get fleet.el2809.c1.do0 2>/dev/null | awk '{print $NF}')
v1=$("$IOCLI" "$SIO" get fleet.el2809.c1.do1 2>/dev/null | awk '{print $NF}')
[ "$v0" = 90 ] && [ "$v1" = 195 ] \
    && ok "EL2809 output bytes split across SM0+SM1" \
    || bad "EL2809 output bytes split across SM0+SM1 ($v0/$v1)"

wait "$PUMP_PID"
PUMP_PID=
grep -q 'in OP using bit-exact' "$WORK/pump.log" \
    && ok "complex fleet bring-up" || bad "complex fleet bring-up"
if grep -q '0 exchange error' "$WORK/pump.log"; then
    ok "multi-region cyclic exchange"
else
    bad "multi-region cyclic exchange"
fi

python3 - "$WORK" <<'PY' && ok "SII topology and bit-exact endpoint images" \
    || bad "SII topology and bit-exact endpoint images"
import json, os, sys
w = sys.argv[1]
topo = json.load(open(os.path.join(w, 'sim', '.topology')))['slaves']
by = {s['part']: s for s in topo}
assert by['EL1859']['tx'] == 1 and by['EL1859']['rx'] == 1
assert len(by['EL1859']['entries']) == 16
assert by['EL2809']['tx'] == 0 and by['EL2809']['rx'] == 2
assert len(by['EL2809']['entries']) == 16
assert by['EL3104']['tx'] == 16 and len(by['EL3104']['entries']) == 44
assert by['ELM7211']['tx'] == 22 and by['ELM7211']['rx'] == 16
assert len(by['ELM7211']['entries']) == 8
raw = open(os.path.join(w, 'sim', 'el3104.c1.tx'), 'rb').read()
assert len(raw) == 16
assert int.from_bytes(raw[2:4], 'little', signed=True) == 100
assert raw[1] & 0x40  # TxPDO State marks the measurement image valid
elm = open(os.path.join(w, 'sim', 'elm7211.c1.tx'), 'rb').read()
assert len(elm) == 22  # concatenated SM3(12) + SM7(10)
actual = int.from_bytes(elm[0:4], 'little', signed=True)
status = int.from_bytes(elm[6:8], 'little')
assert status & 0x006f == 0x0027, hex(status)  # operation enabled
assert actual > 850, actual                    # approached target 1000
PY

echo "----"
echo "complex_layout_e2e: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
