#!/usr/bin/env bash
# monolith/filetransport_inprocess.sh — key= file transports in a
# MONOLITHIC executable are pumped in-process: sensor.bin -> %I ->
# ST (+1) -> %Q -> actuator.bin, with --deploy-map injected at compile
# time and no bridge process anywhere.
set -u
cd "$(dirname "$0")/../.."

TPLCC=${TPLCC:-./compiler/target/debug/tplcc}
BUILD=${BUILD:-./build}
pass=0; fail=0
ok()  { echo "PASS $1"; pass=$((pass+1)); }
bad() { echo "FAIL $1"; fail=$((fail+1)); }

W=$(mktemp -d)
IMG=/tplc_mono_file_$$
PLC=
cleanup() {
    [ -n "$PLC" ] && kill "$PLC" 2>/dev/null
    rm -f /dev/shm/tplc_mono_file_$$
    rm -rf "$W"
}
trap cleanup EXIT

[ -x "$TPLCC" ] && [ -x "$BUILD/tplc-image" ] \
    || { echo "SKIP: no tplcc/build tree"; exit 77; }
[ -f build/runtime-core/manifest.json ] \
    || { echo "SKIP: no runtime-core manifest"; exit 77; }

mkdir -p "$W/sim"
cat > "$W/fileio.st" <<'EOF'
PROGRAM FileIo
VAR
    inp  AT %IB0 : BYTE;
    outp AT %QB0 : BYTE;
END_VAR
outp := inp + 1;
END_PROGRAM
EOF
cat > "$W/deploy.map" <<'EOF'
image in 4 out 4
in  off=0 size=1 key=sensor.bin
out off=0 size=1 key=actuator.bin safe=zero
EOF

"$TPLCC" build "$W/fileio.st" --monolith --deploy-map "$W/deploy.map" \
    -o "$W/fileio.tplx" >"$W/build.log" 2>&1 \
    && ok "monolith build with --deploy-map" \
    || { bad "monolith build"; tail -5 "$W/build.log"; echo "== $pass pass, $fail fail"; exit 1; }

"$BUILD/tplc-image" create "$IMG" 64 64 >/dev/null 2>&1
"$W/fileio.tplx" --image "$IMG" --packages "$W/pkg" --ctl "$W/plc.ctl" --simdir "$W/sim" \
    >"$W/run.log" 2>&1 &
PLC=$!
sleep 1.5
kill -0 "$PLC" 2>/dev/null || { bad "monolith died"; tail -8 "$W/run.log"; echo "== $pass pass, $fail fail"; exit 1; }

grep -q "file pump in-process" "$W/run.log" \
    && ok "in-process file pump started" \
    || bad "no file pump log line: $(tail -3 "$W/run.log")"

# input file -> logic -> output file
python3 -c "open('$W/sim/sensor.bin','wb').write(bytes([41]))"
got=""
for i in $(seq 1 50); do
    [ -f "$W/sim/actuator.bin" ] && got=$(python3 -c "print(open('$W/sim/actuator.bin','rb').read().hex())" 2>/dev/null)
    [ "$got" = "2a" ] && break
    sleep 0.1
done
if [ "$got" = "2a" ]; then
    ok "file transport round trip: sensor.bin=41 -> actuator.bin=42"
else
    bad "actuator.bin never became 2a (got '${got:-missing}')"
fi

# changing inputs track continuously — not a one-shot fluke
python3 -c "open('$W/sim/sensor.bin','wb').write(bytes([100]))"
got=""
for i in $(seq 1 50); do
    got=$(python3 -c "print(open('$W/sim/actuator.bin','rb').read().hex())" 2>/dev/null)
    [ "$got" = "65" ] && break
    sleep 0.1
done
if [ "$got" = "65" ]; then
    ok "input changes track continuously (100 -> 101)"
else
    bad "no tracking (got '${got:-?}' want 65)"
fi

# no bridge may exist — the monolith pumps files itself
if pgrep -P "$PLC" -x tether-plc-bridge >/dev/null 2>&1; then
    bad "bridge child exists — in-process pumping not proven"
else
    ok "no bridge child — file pumping is in-process"
fi

echo "== $pass pass, $fail fail"
[ "$fail" -eq 0 ]
