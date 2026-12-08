#!/usr/bin/env bash
# tc3_http.sh — generic HTTP(S) client e2e: FB_HttpRequest through
# the tplc-http shim and the out-of-sandbox tplc-netd helper
# (libcurl) against a python HTTP peer on 8180.
# Requires: tplcc, tether-plc-sim, tplc-image, tplc-netd, python3.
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
    && [ -x "$BUILD/tplc-image" ] && [ -x "$BUILD/tplc-netd" ] \
    && command -v python3 >/dev/null \
    || { echo "SKIP: no tplcc/build tree/python3"; exit 77; }

python3 tests/compat/http_test_peer.py 8180 >"$WORK/peer.log" 2>&1 &
PEER=$!
sleep 0.4
trap 'kill $PEER 2>/dev/null; rm -rf "$WORK"' EXIT

"$TPLCC" build tests/compat/http_case.st \
    -o "$WORK/http_case.tplc" >"$WORK/build.log" 2>&1 \
    && ok "case build" \
    || { bad "case build"; tail -5 "$WORK/build.log"; \
         echo "== $pass pass, $fail fail"; exit 1; }

{
    for i in $(seq 0 1199); do
        t=$((i * 10000000))
        if [ "$i" -eq 1199 ]; then
            echo "step $i time=$t in 0=00 expect 0=0F000000"
        else
            echo "step $i time=$t in 0=00"
        fi
    done
} > "$WORK/http.steps"

IMG=/tplc_http_$$; CTL="$WORK/http.ctl"
"$BUILD/tether-plc-sim" --image "$IMG" --package "$WORK/http_case.tplc" \
    --steps "$WORK/http.steps" --plc "$BUILD/tether-plc" \
    --ctl "$CTL" --settle-ms 800 --hold-ms 1 >"$WORK/sim.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "all matched" "$WORK/sim.log"; then
    ok "sim replay: get/post/404/dead"
else
    bad "sim replay"
    tail -8 "$WORK/sim.log"
fi

echo "== $pass pass, $fail fail"
[ $fail -eq 0 ]
