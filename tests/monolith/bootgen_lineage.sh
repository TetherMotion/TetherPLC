#!/usr/bin/env bash
# monolith/bootgen_lineage.sh — crash recovery boots the DEPLOYED
# generation, not the factory-embedded one.  Industrial analogue of a
# boot project in flash: a monolith hot-swapped to generation N must
# recover generation N when the process is killed and restarted, or
# the plant runs the wrong logic after every crash.
#
#   swap to v2 → kill -9 → reboot → v2 logic live (not embedded v1)
#   unload → bootgen mirror dropped → reboot boots the embedded program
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
IMG=/tplc_bootgen_$$
CTL=$WORK/plc.ctl
PLC=
cleanup() {
    [ -n "$PLC" ] && kill -9 "$PLC" 2>/dev/null
    pgrep -f "bootgen_$$" 2>/dev/null | while read -r p; do kill -9 "$p" 2>/dev/null; done
    rm -f "/dev/shm/tplc_bootgen_$$"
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
    cnt AT %QW0 : WORD;
    dbl AT %QW2 : WORD;
END_VAR
cnt := cnt + 1;
dbl := cnt * 2;
END_PROGRAM
ST

"$TPLCC" build "$WORK/v1.st" -o "$WORK/v1.tplc" >/dev/null 2>&1
"$TPLCC" build "$WORK/v2.st" --change-against "$WORK/v1.tplc" \
    -o "$WORK/v2.tplc" >/dev/null 2>&1
"$TPLCC" build "$WORK/v1.st" --monolith -o "$WORK/v1.tplx" >/dev/null 2>&1 \
    && ok "monolith build" || { bad "monolith build"; echo "== $pass pass, $fail fail"; exit 1; }

OFF=""
readw() {
    [ -n "$OFF" ] || OFF=$("$BUILD/tplc-image" dump $IMG 2>/dev/null | awk '/^out_area/{print $3}')
    dd if="/dev/shm/${IMG#/}" bs=1 skip=$((OFF+$1)) count=2 2>/dev/null | od -An -tx2 | tr -d ' \n'
}

boot() {
    "$BUILD/tplc-image" create $IMG 64 64 >/dev/null 2>&1
    "$WORK/v1.tplx" --image $IMG --ctl $CTL --packages "$WORK/pkg" \
        >"$WORK/rt$1.log" 2>&1 &
    PLC=$!
    for i in $(seq 1 60); do [ -S "$CTL" ] && break; sleep 0.1; done
    [ -S "$CTL" ]
}

boot 1 || { bad "initial boot"; echo "== $pass pass, $fail fail"; exit 1; }
sleep 1.2
c1=$((16#$(readw 0)))
[ "$c1" -gt 30 ] && ok "v1 scanning (cnt=$c1)" || bad "v1 scanning (cnt=$c1)"
d1=$(readw 2)
[ "$d1" = "0000" ] && ok "no v2 logic before swap (dbl=0)" || bad "pre-swap dbl=$d1"

# --- hot-swap to v2, then verify the lineage mirror exists -----------
"$TPLC" ctl $CTL swap "$WORK/v2.tplc" >/dev/null 2>&1 \
    && ok "swap to v2 accepted" || bad "swap to v2"
sleep 1
ls "$WORK/pkg"/bootgen-*.tplc >/dev/null 2>&1 \
    && ok "bootgen mirror written on swap" \
    || { bad "bootgen mirror written on swap"; ls "$WORK/pkg" 2>/dev/null; }

# --- crash: SIGKILL, no clean shutdown, no freeze --------------------
kill -9 "$PLC" 2>/dev/null
wait "$PLC" 2>/dev/null
PLC=
rm -f "/dev/shm/tplc_bootgen_$$" $CTL
ok "process crashed (kill -9)"

# --- reboot the same monolith: must boot v2, not embedded v1 ---------
boot 2 || { bad "reboot after crash"; echo "== $pass pass, $fail fail"; exit 1; }
grep -q "bootgen lineage" "$WORK/rt2.log" \
    && ok "bootgen lineage boot logged" \
    || bad "bootgen lineage boot logged"
sleep 1.2
# Stop before comparing the two output words: separate dd reads otherwise
# race the 10 ms scan and can straddle several increments even though the
# logic itself is correct.  The later unload path already stops idempotently.
"$TPLC" ctl $CTL stop >/dev/null 2>&1 || true
sleep 0.1
c2=$((16#$(readw 0)))
d2=$((16#$(readw 2)))
[ "$c2" -gt 10 ] && [ "$d2" -gt 0 ] \
    && ok "DEPLOYED generation live after crash recovery (cnt=$c2 dbl=$d2)" \
    || bad "crash recovery generation wrong (cnt=$c2 dbl=$d2 — v1 has no dbl)"
exp=$((c2 * 2))
[ "$d2" -ge $((exp - 4)) ] && [ "$d2" -le $((exp + 4)) ] \
    && ok "v2 logic computes (dbl ~ 2*cnt)" \
    || bad "v2 logic computes (dbl=$d2 vs $exp)"

# --- unload drops the mirror: reboot must boot the embedded program --
"$TPLC" ctl $CTL stop >/dev/null 2>&1
"$TPLC" ctl $CTL unload >/dev/null 2>&1
sleep 0.3
ls "$WORK/pkg"/bootgen-*.tplc >/dev/null 2>&1 \
    && bad "unload drops the bootgen mirror" \
    || ok "unload drops the bootgen mirror"
# stop/prepare/start is the WebUI's normal activation path.  It must
# mirror lineage exactly like a hot swap; regression coverage matters
# because prepare extracts .tplc input to a temporary module internally.
"$TPLC" ctl $CTL prepare "$WORK/v2.tplc" >/dev/null 2>&1     && ok "prepare v2 package accepted" || bad "prepare v2 package"
ls "$WORK/pkg"/bootgen-*.tplc >/dev/null 2>&1     && ok "bootgen mirror written on prepare"     || { bad "bootgen mirror written on prepare"; ls "$WORK/pkg" 2>/dev/null; }
"$TPLC" ctl $CTL unload >/dev/null 2>&1
ls "$WORK/pkg"/bootgen-*.tplc >/dev/null 2>&1     && bad "second unload drops the bootgen mirror"     || ok "second unload drops the bootgen mirror"
kill -9 "$PLC" 2>/dev/null; wait "$PLC" 2>/dev/null; PLC=
rm -f "/dev/shm/tplc_bootgen_$$" $CTL

# v1 embedded boots fresh — but the bootgen is gone so we expect v1.
# regenerate v1 as a package-boot to prove embedded fallback: simplest
# positive proof is that the boot log does NOT mention bootgen.
boot 3 || { bad "reboot after unload"; echo "== $pass pass, $fail fail"; exit 1; }
grep -q "bootgen lineage" "$WORK/rt3.log" \
    && bad "embedded fallback after unload (bootgen still booted)" \
    || ok "embedded fallback after unload"
sleep 1
d3=$(readw 2)
[ "$d3" = "0000" ] \
    && ok "embedded v1 logic running again (dbl=0)" \
    || bad "embedded v1 logic running again (dbl=$d3)"

echo "== $pass pass, $fail fail"
[ "$fail" -eq 0 ]
