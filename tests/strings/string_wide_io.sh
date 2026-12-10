#!/usr/bin/env bash
# string_wide_io.sh — post-255 STRING ABI regression: literals,
# assignment, comparisons, MID/LEFT, and CONCAT truncation must retain
# lengths above 255 in the u16 length-prefix representation.
set -u
cd "$(dirname "$0")/../.."
TPLCC=${TPLCC:-compiler/target/debug/tplcc}
BUILD=${BUILD:-./build}
[ -x "$TPLCC" ] || { echo "tplcc missing: $TPLCC" >&2; exit 77; }
[ -x "$BUILD/tether-plc-sim" ] || { echo "tether-plc-sim missing" >&2; exit 77; }
pass=0; fail=0
ok()  { echo "PASS $1"; pass=$((pass+1)); }
bad() { echo "FAIL $1"; fail=$((fail+1)); }
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

"$TPLCC" build tests/strings/string_wide_case.st \
    -o "$WORK/string_wide.tplc" >/dev/null 2>&1 \
    && ok "string_wide_case build" \
    || { bad "string_wide_case build"; echo "== $pass pass, $fail fail"; exit 1; }

cat > "$WORK/string_wide.steps" <<'STEPS'
step 8 time=10000000 expect 0=07 expect 2=2c expect 3=01 expect 4=ff expect 5=01
STEPS

IMG=/tplc_strwide_$$; CTL="$WORK/string_wide.ctl"
"$BUILD/tether-plc-sim" --image "$IMG" --package "$WORK/string_wide.tplc" \
    --steps "$WORK/string_wide.steps" --plc "$BUILD/tether-plc" \
    --ctl "$CTL" --settle-ms 500 >"$WORK/sim.log" 2>&1
rc=$?
if [ $rc -eq 0 ] && grep -q "all matched" "$WORK/sim.log"; then
    ok "sim replay: len 300, comparisons/slices, concat clamp 511"
else
    bad "sim replay: len 300, comparisons/slices, concat clamp 511"
    tail -20 "$WORK/sim.log"
fi

echo "== $pass pass, $fail fail"
[ $fail -eq 0 ]
