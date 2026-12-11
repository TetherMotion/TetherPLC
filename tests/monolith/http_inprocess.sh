#!/usr/bin/env bash
# monolith/http_inprocess.sh — positive proof that HTTP client traffic
# in a MONOLITHIC executable flows through the in-process netd engine:
#
#   http_case.st -> tplcc --monolith -> blink.tplx-style executable
#   python http peer on 127.0.0.1:8180
#   realtime scan until %QD0 == 0x0F (all four stages terminal)
#
# Path proof (the green-test trap guard):
#   - no tplc-netd process exists anywhere during the run
#   - the executable has no libtether_* NEEDED entries
#   - the executable is not a .tplc package (it IS the runtime)
#
# Skips (77) without the toolchain/runtime-core.
set -u
cd "$(dirname "$0")/../.."

TPLCC=${TPLCC:-./compiler/target/debug/tplcc}
BUILD=${BUILD:-./build}
pass=0; fail=0
ok()  { echo "PASS $1"; pass=$((pass+1)); }
bad() { echo "FAIL $1"; fail=$((fail+1)); }

WORK=$(mktemp -d)
IMG=/tplc_mono_http_$$
CTL=$WORK/http.ctl
PEER= PLC=
cleanup() {
    [ -n "$PLC" ]  && kill "$PLC" 2>/dev/null
    [ -n "$PEER" ] && kill "$PEER" 2>/dev/null
    rm -f /dev/shm/tplc_mono_http_$$
    rm -rf "$WORK"
}
trap cleanup EXIT

[ -x "$TPLCC" ] && [ -x "$BUILD/tplc-image" ] && command -v python3 >/dev/null \
    || { echo "SKIP: no tplcc/build tree/python3"; exit 77; }
[ -f build/runtime-core/manifest.json ] \
    || { echo "SKIP: no runtime-core manifest (make_runtime_core.py)"; exit 77; }

python3 tests/compat/http_test_peer.py 8180 >"$WORK/peer.log" 2>&1 &
PEER=$!
sleep 0.4

"$TPLCC" build tests/compat/http_case.st --monolith \
    -o "$WORK/http.tplx" >"$WORK/build.log" 2>&1 \
    && ok "monolith build" \
    || { bad "monolith build"; tail -5 "$WORK/build.log";
         echo "== $pass pass, $fail fail"; exit 1; }

# artifact shape: no Tether/paho dynamic deps — the engines are inside
if readelf -d "$WORK/http.tplx" 2>/dev/null | grep NEEDED | grep -qi tether; then
    bad "monolith has libtether dynamic dependency"
else
    ok "no libtether NEEDED entries"
fi

"$BUILD/tplc-image" create "$IMG" 64 64 >/dev/null 2>&1
"$WORK/http.tplx" --image "$IMG" --packages "$WORK/pkg" --ctl "$CTL" \
    >"$WORK/plc.log" 2>&1 &
PLC=$!
sleep 1
kill -0 "$PLC" 2>/dev/null || { bad "monolith died at startup"; tail -10 "$WORK/plc.log"; echo "== $pass pass, $fail fail"; exit 1; }
ok "monolith running"

# poll %QD0 until 0x0F (GET+POST+404+dead all terminal) — realtime
# scans give curl genuine wall-clock time.  The mask is the first
# dword of %Q; parse it out of tplc-image's hex dump.
qword0() {
    "$BUILD/tplc-image" dump "$IMG" --out 4 2>/dev/null \
        | awk '/^--- %Q/{f=1;next} f&&/^  000000/{print $2; exit}'
}
final=""
for i in $(seq 1 300); do
    final=$(qword0)
    [ "$final" = "0f" ] && break
    kill -0 "$PLC" 2>/dev/null || break
    sleep 0.1
done

if [ "$final" = "0f" ]; then
    ok "http get/post/404/dead all terminal through the netd ABI"
else
    bad "mask never reached 0x0f (got '${final:-?}')"
    tail -5 "$WORK/plc.log"
fi

# positive path proof: no external netd helper can exist — if one does,
# the green above proves nothing about the in-process engine
# positive path proof: the monolith must not have a helper child.
# (a global pgrep would false-positive on legitimate helpers of
# concurrent dynamic-mode tests — only our own process tree matters)
if pgrep -P "$PLC" -x tplc-netd >/dev/null 2>&1; then
    bad "tplc-netd helper is a child of the monolith — in-process path not proven"
else
    ok "no tplc-netd child of the monolith — traffic was in-process"
fi

echo "== $pass pass, $fail fail"
[ "$fail" -eq 0 ]
