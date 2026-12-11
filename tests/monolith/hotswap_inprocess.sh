#!/usr/bin/env bash
# monolith/hotswap_inprocess.sh — positive proof of the architectural
# linchpin: a monolithic executable hot-swaps program logic IN-PROCESS.
#
# The matrix once claimed "the monolith cannot hot-swap in-process" —
# wrong: the executable is dynamically linked against glibc, dlopen
# works, and the prepare/swap/shadow machinery does not care how
# generation 0 was loaded. Proven here:
#
#   shadow-load + byte-level diff stream against the active program
#   ctl swap across a layout change in a running monolith:
#     - migration continuity (counter does not reset)
#     - new logic executes immediately (added variable computes)
#     - the process never exits (same pid throughout)
#     - zero helper children appear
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
IMG=/tplc_mono_hs_$$
CTL=$WORK/plc.ctl
PLC=
cleanup() {
    [ -n "$PLC" ] && kill "$PLC" 2>/dev/null
    rm -f "/dev/shm/tplc_mono_hs_$$"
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
# v2: added output + layout shift — migration required, and the new
# logic is observable at %QW2 as soon as it runs
cat > "$WORK/v2.st" <<'ST'
PROGRAM P
VAR
    cnt AT %QW0 : WORD;
    dbl AT %QW2 : WORD;
END_VAR
cnt := cnt + 1;
dbl := cnt * 2;
END_PROGRAM
ST
# v3: same layout as v1 — clean shadow candidate
cat > "$WORK/v3.st" <<'ST'
PROGRAM P
VAR
    cnt AT %QW0 : WORD;
END_VAR
cnt := cnt + 2;
END_PROGRAM
ST

"$TPLCC" build "$WORK/v1.st" -o "$WORK/v1.tplc" >/dev/null 2>&1 \
    || { bad "v1 package build"; echo "== $pass pass, $fail fail"; exit 1; }
for v in v2 v3; do
    "$TPLCC" build "$WORK/$v.st" --change-against "$WORK/v1.tplc" \
        -o "$WORK/$v.tplc" >/dev/null 2>&1 \
        || { bad "$v package build"; echo "== $pass pass, $fail fail"; exit 1; }
done
"$TPLCC" build "$WORK/v1.st" --monolith -o "$WORK/v1.tplx" >/dev/null 2>&1 \
    && ok "monolith build" || { bad "monolith build";
         echo "== $pass pass, $fail fail"; exit 1; }

OFF=""
readw() {
    [ -n "$OFF" ] || OFF=$("$BUILD/tplc-image" dump $IMG 2>/dev/null | awk '/^out_area/{print $3}')
    dd if="/dev/shm/${IMG#/}" bs=1 skip=$((OFF+$1)) count=2 2>/dev/null | od -An -tx2 | tr -d ' \n'
}

"$BUILD/tplc-image" create $IMG 64 64 >/dev/null
"$WORK/v1.tplx" --image $IMG --packages "$WORK/pkg" --ctl $CTL >"$WORK/rt.log" 2>&1 &
PLC=$!
for i in $(seq 1 60); do [ -S "$CTL" ] && break; sleep 0.1; done
[ -S "$CTL" ] || { bad "monolith boot"; echo "== $pass pass, $fail fail"; exit 1; }
sleep 1.5
cpre=$((16#$(readw 0)))
[ "$cpre" -gt 50 ] && ok "monolith scanning (cnt=$cpre)" || bad "monolith scanning (cnt=$cpre)"

# --- shadow mode first: candidate chained against the ACTIVE layout --
"$TPLC" ctl $CTL shadow-load "$WORK/v3.tplc" >/dev/null 2>&1 \
    && ok "shadow-load accepted in monolith" \
    || bad "shadow-load accepted in monolith"
sleep 1
ST=$("$TPLC" ctl $CTL shadow-status 2>&1)
echo "$ST" | grep -q "cycles" \
    && ok "shadow candidate cycles in parallel" \
    || { bad "shadow candidate cycles in parallel"; echo "$ST" | head -2; }
CMP=$("$TPLC" ctl $CTL shadow-compare 2>&1)
echo "$CMP" | grep -qE "diffs [1-9]|img\+" \
    && ok "byte-level diff stream live (logic divergence tracked)" \
    || bad "byte-level diff stream live"
"$TPLC" ctl $CTL shadow-drop >/dev/null 2>&1

# --- in-process hot-swap across a layout change ----------------------
"$TPLC" ctl $CTL swap "$WORK/v2.tplc" >/dev/null 2>&1 \
    && ok "ctl swap accepted" \
    || bad "ctl swap accepted"
sleep 1.5
cpost=$((16#$(readw 0)))
dbl=$((16#$(readw 2)))
[ "$cpost" -gt "$cpre" ] \
    && ok "migration continuity in-process ($cpre -> $cpost, no reset)" \
    || bad "migration continuity in-process ($cpre -> $cpost)"
exp=$((cpost * 2))
[ "$dbl" -ge $((exp - 4)) ] && [ "$dbl" -le $((exp + 4)) ] \
    && ok "swapped logic executes (dbl=$dbl ~ 2*cnt=$exp)" \
    || bad "swapped logic executes (dbl=$dbl vs 2*cnt=$exp)"

# same process throughout — no replacement happened
kill -0 "$PLC" 2>/dev/null \
    && ok "same process still alive (no process replacement)" \
    || bad "same process still alive"
# and no helper children appeared
nh=$(pgrep -P "$PLC" 2>/dev/null | wc -l)
[ "$nh" -eq 0 ] \
    && ok "zero child processes after the swap" \
    || bad "zero child processes after the swap ($nh)"

echo "== $pass pass, $fail fail"
[ "$fail" -eq 0 ]
