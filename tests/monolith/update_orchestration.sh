#!/usr/bin/env bash
# monolith/update_orchestration.sh — positive proof of `tplc update`:
# orchestrated executable replacement with automatic rollback.
#
#   success path: v1 -> v2 across a LAYOUT CHANGE — counter continuity
#                 proves freeze/resume ran inside the orchestration
#   failure path: update to a binary that dies instantly -> health
#                 window misses -> automatic rollback to the .prev
#                 copy, ctl healthy again, state rewound not lost
#
# Skips (77) without the toolchain/runtime-core.
set -u
cd "$(dirname "$0")/../.."

TPLCC=${TPLCC:-./compiler/target/debug/tplcc}
TPLC=${TPLC:-./compiler/target/debug/tplc}
BUILD=${BUILD:-./build}
pass=0; fail=0
ok()  { echo "PASS $1"; pass=$((pass+1)); }
bad() { echo "FAIL $1"; fail=$((fail+1)); }

WORK=$(mktemp -d)
IMG=/tplc_mono_uo_$$
CTL=$WORK/plc.ctl
cleanup() {
    for p in $(pgrep -f "$WORK" 2>/dev/null); do kill "$p" 2>/dev/null; done
    rm -f "/dev/shm/tplc_mono_uo_$$"
    rm -rf "$WORK"
}
trap cleanup EXIT

[ -x "$TPLCC" ] && [ -x "$TPLC" ] && [ -x "$BUILD/tplc-image" ] \
    || { echo "SKIP: no tplcc/tplc/build tree"; exit 77; }
[ -f build/runtime-core/manifest.json ] \
    || { echo "SKIP: no runtime-core manifest"; exit 77; }

cat > "$WORK/v1.st" <<'ST'
PROGRAM P
VAR
    cnt AT %QW0 : WORD;
END_VAR
cnt := cnt + 1;
END_PROGRAM
ST
cat > "$WORK/v2.st" <<'ST'
PROGRAM P
VAR
    inserted : DWORD := 16#DEAD;
    cnt AT %QW0 : WORD;
END_VAR
cnt := cnt + 1;
END_PROGRAM
ST

"$TPLCC" build "$WORK/v1.st" -o "$WORK/v1.tplc" >/dev/null 2>&1
"$TPLCC" build "$WORK/v1.st" --monolith -o "$WORK/v1.tplx" >/dev/null 2>&1 \
    && ok "v1 monolith build" || bad "v1 monolith build"
"$TPLCC" build "$WORK/v2.st" --monolith --change-against "$WORK/v1.tplc" \
    -o "$WORK/v2.tplx" >/dev/null 2>&1 \
    && ok "v2 monolith build (--change-against)" || bad "v2 monolith build"

read_cnt() {
    local off hex
    off=$("$BUILD/tplc-image" dump $IMG 2>/dev/null | awk '/^out_area/{print $3}')
    [ -n "$off" ] || { echo 0; return; }
    hex=$(dd if="/dev/shm/${IMG#/}" bs=1 skip="$off" count=2 2>/dev/null | od -An -tx2 | tr -d ' \n')
    echo $((16#${hex:-0}))
}

"$BUILD/tplc-image" create $IMG 64 64 >/dev/null
"$WORK/v1.tplx" --image $IMG --packages "$WORK/pkg" --ctl $CTL --freeze "$WORK/handoff.bin" \
    >"$WORK/rt1.log" 2>&1 &
for i in $(seq 1 60); do [ -S "$CTL" ] && break; sleep 0.1; done
[ -S "$CTL" ] || { bad "v1 boot"; echo "== $pass pass, $fail fail"; exit 1; }
sleep 2
cpre=$(read_cnt)
[ "$cpre" -gt 100 ] && ok "v1 counter free-runs ($cpre)" \
    || bad "v1 counter free-runs ($cpre)"

# --- success path: orchestrated update across a layout change --------
OUT=$("$TPLC" update "$WORK/v2.tplx" --ctl $CTL 2>&1)
echo "$OUT" | grep -q "update: SUCCESS" \
    && ok "orchestrated update reports success" \
    || { bad "orchestrated update reports success"; echo "$OUT" | head -4; }
echo "$OUT" | grep -q "state frozen" \
    && ok "freeze ran inside the orchestration" \
    || bad "freeze ran inside the orchestration"
sleep 1
cpost=$(read_cnt)
[ "$cpost" -ge "$cpre" ] \
    && ok "counter continuity through layout-changing update ($cpre -> $cpost)" \
    || bad "counter continuity through layout-changing update ($cpre -> $cpost)"
[ -f "$WORK/v1.tplx.prev" ] \
    && ok "rollback copy retained at <exe>.prev" \
    || bad "rollback copy retained at <exe>.prev"
# exactly one successor process, predecessor gone
nv=$(pgrep -f "$WORK/v2.tplx" 2>/dev/null | wc -l)
no=$(pgrep -f "$WORK/v1.tplx --image" 2>/dev/null | wc -l)
[ "$nv" -ge 1 ] && [ "$no" -eq 0 ] \
    && ok "exactly the successor runs (predecessor replaced)" \
    || bad "exactly the successor runs (v2=$nv v1=$no)"

# --- failure path: dead-on-arrival binary triggers rollback ----------
cp /bin/false "$WORK/bad.tplx"
cpre2=$(read_cnt)
OUT=$("$TPLC" update "$WORK/bad.tplx" --ctl $CTL --health-timeout-ms 3000 2>&1)
echo "$OUT" | grep -q "rolling back" \
    && ok "unhealthy successor triggers rollback" \
    || { bad "unhealthy successor triggers rollback"; echo "$OUT" | head -4; }
echo "$OUT" | grep -q "rollback RESTORED" \
    && ok "rollback copy respawned" \
    || bad "rollback copy respawned"
sleep 1
if "$TPLC" ctl $CTL ping >/dev/null 2>&1; then
    ok "ctl healthy after rollback"
else
    bad "ctl healthy after rollback"
fi
cback=$(read_cnt)
# rewound to the freeze point or beyond — never zero (fresh boot)
[ "$cback" -ge "$cpre" ] \
    && ok "rollback preserves state (rewound to freeze point: $cback >= $cpre)" \
    || bad "rollback preserves state (got $cback, freeze was >= $cpre)"

echo "== $pass pass, $fail fail"
[ "$fail" -eq 0 ]
