#!/usr/bin/env bash
# smtp_tls.sh — SMTP-over-libcurl TLS modes (ABI v2): a self-signed
# peer (tests/compat/smtp_tls_test_peer.py) serves STARTTLS on 2526
# and implicit TLS on 2527; tests/compat/smtp_tls_case.st drives
# FB_SmtpSend with TLS_MODE/TLS_FLAGS:
#   STARTTLS + skip-verify -> ok(250), STARTTLS + full verify ->
#   transport error, implicit TLS + skip-verify -> ok(250).
# Requires: tplcc, tether-plc-sim, tplc-image, python3, openssl.
set -u
cd "$(dirname "$0")/../.."

TPLCC=${TPLCC:-./compiler/target/debug/tplcc}
BUILD=${BUILD:-./build}
pass=0; fail=0
ok()  { echo "PASS $1"; pass=$((pass+1)); }
bad() { echo "FAIL $1"; fail=$((fail+1)); }

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

[ -x "$TPLCC" ] && [ -x "$BUILD/tether-plc-sim" ] \
    && [ -x "$BUILD/tplc-image" ] && command -v python3 >/dev/null \
    && command -v openssl >/dev/null \
    || { echo "SKIP: no tplcc/build tree/python3/openssl"; exit 77; }

openssl req -x509 -newkey rsa:2048 -nodes \
    -keyout "$WORK/key.pem" -out "$WORK/cert.pem" -days 1 \
    -subj "/CN=localhost" -addext "subjectAltName=IP:127.0.0.1" >/dev/null 2>&1 \
    || { echo "SKIP: openssl cert generation failed"; exit 77; }

python3 tests/compat/smtp_tls_test_peer.py "$WORK/cert.pem" "$WORK/key.pem" \
    starttls 2526 >"$WORK/smtp-stls.log" 2>&1 &
STLS=$!
python3 tests/compat/smtp_tls_test_peer.py "$WORK/cert.pem" "$WORK/key.pem" \
    implicit 2527 >"$WORK/smtp-impl.log" 2>&1 &
IMPL=$!
sleep 0.5
trap 'kill $STLS $IMPL 2>/dev/null; rm -rf "$WORK"' EXIT

"$TPLCC" build tests/compat/smtp_tls_case.st \
    -o "$WORK/smtp_tls_case.tplc" >"$WORK/build.log" 2>&1 \
    && ok "case build" \
    || { bad "case build"; tail -5 "$WORK/build.log"; \
         echo "== $pass pass, $fail fail"; exit 1; }

{
    for i in $(seq 0 399); do
        t=$((i * 10000000))
        if [ "$i" -eq 399 ]; then
            echo "step $i time=$t in 0=00 expect 0=07000000"
        else
            echo "step $i time=$t in 0=00"
        fi
    done
} > "$WORK/tls.steps"

IMG=/tplc_smtptls_$$; CTL="$WORK/tls.ctl"
"$BUILD/tether-plc-sim" --image "$IMG" --package "$WORK/smtp_tls_case.tplc" \
    --steps "$WORK/tls.steps" --plc "$BUILD/tether-plc" \
    --ctl "$CTL" --settle-ms 800 >"$WORK/sim.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "all matched" "$WORK/sim.log"; then
    ok "sim replay: starttls/verify-fail/implicit"
else
    bad "sim replay"
    tail -8 "$WORK/sim.log"
fi
grep -q "subj=TLS Starttls" "$WORK/smtp-stls.log" \
    && ok "starttls peer saw message" || bad "starttls peer saw message"
grep -q "subj=TLS Implicit" "$WORK/smtp-impl.log" \
    && ok "implicit peer saw message" || bad "implicit peer saw message"
# the full-verification attempt must NOT have delivered
if grep -q "subj=TLS Verify Fail" "$WORK/smtp-stls.log"; then
    bad "verify-fail message leaked"
else
    ok "verify-fail message not delivered"
fi

echo "== $pass pass, $fail fail"
[ $fail -eq 0 ]
