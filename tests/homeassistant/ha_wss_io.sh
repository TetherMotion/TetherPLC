#!/usr/bin/env bash
# ha_wss_io.sh — FB_HaApi OP5 over TLS (wss) end-to-end.
# Positive: SSL_CERT_FILE trust in the plc env -> full auth/subscribe/
# event flow through the out-of-sandbox netd websocket transport.
# Negative: without the CA trust the upgrade must NOT complete
# (libcurl verification rejects the unknown CA — TLS semantics real).
set -u
cd "$(dirname "$0")/../.."
TPLCC=${TPLCC:-compiler/target/debug/tplcc}
BUILD=${BUILD:-./build}
FAKE=${HA_WSS_FAKE:-tests/homeassistant/ha_wss_fake.py}
PORT=${HA_WSS_PORT:-11993}
[ -x "$TPLCC" ] || { echo "tplcc missing: $TPLCC" >&2; exit 77; }
[ -x "$BUILD/tether-plc-sim" ] || { echo "tether-plc-sim missing" >&2; exit 77; }
command -v python3 >/dev/null 2>&1 || { echo "python3 missing" >&2; exit 77; }
command -v openssl >/dev/null 2>&1 || { echo "openssl missing" >&2; exit 77; }
pass=0; fail=0
ok()  { echo "PASS $1"; pass=$((pass+1)); }
bad() { echo "FAIL $1"; fail=$((fail+1)); }
WORK=$(mktemp -d)
trap 'kill $SRV_PID 2>/dev/null; rm -rf "$WORK"' EXIT

# --- PKI: local CA + server cert for 127.0.0.1/localhost
openssl req -x509 -newkey rsa:2048 -keyout "$WORK/ca.key" -out "$WORK/ca.crt" \
    -days 2 -nodes -subj "/CN=tplc-wss-test-ca" >/dev/null 2>&1
cat > "$WORK/san.cnf" <<'EOF'
[req]
distinguished_name = dn
req_extensions = ext
[dn]
[ext]
subjectAltName = IP:127.0.0.1,DNS:localhost
EOF
openssl req -newkey rsa:2048 -keyout "$WORK/srv.key" -out "$WORK/srv.csr" \
    -nodes -subj "/CN=localhost" -config "$WORK/san.cnf" >/dev/null 2>&1
openssl x509 -req -in "$WORK/srv.csr" -CA "$WORK/ca.crt" -CAkey "$WORK/ca.key" \
    -CAcreateserial -out "$WORK/srv.crt" -days 2 -extensions ext \
    -extfile "$WORK/san.cnf" >/dev/null 2>&1
[ -s "$WORK/srv.crt" ] && ok "pki generated" || { bad "pki generated"; echo "== $pass pass, $fail fail"; exit 1; }

FRAMES="$WORK/frames.jsonl"
python3 "$FAKE" "$PORT" "$FRAMES" "$WORK/srv.crt" "$WORK/srv.key" >"$WORK/srv.log" 2>&1 &
SRV_PID=$!
sleep 0.7
kill -0 "$SRV_PID" 2>/dev/null || { bad "wss fake start"; cat "$WORK/srv.log"; echo "== $pass pass, $fail fail"; exit 1; }

"$TPLCC" build tests/homeassistant/ha_wss_case.st \
    -o "$WORK/ha_wss_case.tplc" >"$WORK/build.log" 2>&1 \
    && ok "wss consumer build" \
    || { bad "wss consumer build"; cat "$WORK/build.log"; echo "== $pass pass, $fail fail"; exit 1; }

{
    for i in $(seq 0 400); do
        t=$((i * 10000000))
        if [ "$i" -eq 400 ]; then
            echo "step $i time=$t in 0=00 expect 0=07"
        else
            echo "step $i time=$t in 0=00"
        fi
    done
} > "$WORK/wss.steps"

# --- positive: CA trusted via SSL_CERT_FILE in the plc environment
IMG=/tplc_hawss_$$; CTL="$WORK/wss.ctl"
SSL_CERT_FILE="$WORK/ca.crt" "$BUILD/tether-plc-sim" --image "$IMG" \
    --package "$WORK/ha_wss_case.tplc" \
    --steps "$WORK/wss.steps" --plc "$BUILD/tether-plc" \
    --ctl "$CTL" --settle-ms 1500 >"$WORK/sim.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "all matched" "$WORK/sim.log"; then
    ok "sim replay: wss upgrade+auth+subscribe+events"
else
    bad "sim replay: wss upgrade+auth+subscribe+events"
    tail -12 "$WORK/sim.log"
fi

if grep -q '"type":"auth"' "$FRAMES" && grep -q '"type":"subscribe_events"' "$FRAMES"; then
    ok "auth+subscribe over verified TLS"
else
    bad "auth+subscribe over verified TLS"; cat "$FRAMES" 2>/dev/null
fi

# --- negative: same target without CA trust — stream must never arm
rm -f "$FRAMES"
IMG2=/tplc_hawssn_$$; CTL2="$WORK/wssn.ctl"
{ for i in $(seq 0 120); do t=$((i * 10000000)); echo "step $i time=$t in 0=00"; done; } > "$WORK/neg.steps"
"$BUILD/tether-plc-sim" --image "$IMG2" \
    --package "$WORK/ha_wss_case.tplc" \
    --steps "$WORK/neg.steps" --plc "$BUILD/tether-plc" \
    --ctl "$CTL2" --settle-ms 800 >"$WORK/simneg.log" 2>&1
if [ -s "$FRAMES" ] && grep -q '"type":"auth"' "$FRAMES" 2>/dev/null; then
    bad "untrusted CA rejected"
else
    ok "untrusted CA rejected"
fi

echo "== $pass pass, $fail fail"
[ $fail -eq 0 ]
