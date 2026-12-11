#!/usr/bin/env bash
# monolith/restart_handoff.sh — positive proof of process-restart
# state handoff for monolithic executables (acceptance matrix:
# "update = orchestrated executable replacement with retain/MIGD
# handoff"). A monolith cannot hot-swap in-process; its update is a
# process replacement, and the state blob must travel:
#
#   v1 counter monolith runs to count N -> ctl freeze -> SIGTERM
#   same binary --resume: counter continues from ~N, not 0 (byte-copy)
#   v2 (variable added, --change-against) --resume: counter survives
#     the layout change (MIGD migration out of the freeze file)
#   corrupt freeze + --resume-required: boot refused (the rollback
#     signal an orchestrator depends on)
#   resume applies ONCE: a stop/start cycle does not rewind state
#
# Path proofs: freeze file magic, resume audit lines, counter values.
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
IMG=/tplc_mono_rh_$$
CTL=$WORK/plc.ctl
PLC=
cleanup() {
    [ -n "$PLC" ] && kill "$PLC" 2>/dev/null
    pkill -f "restart_handoff.$$" 2>/dev/null
    rm -f /dev/shm/tplc_mono_rh_$$
    rm -rf "$WORK"
}
trap cleanup EXIT

[ -x "$TPLCC" ] && [ -x "$TPLC" ] && [ -x "$BUILD/tplc-image" ] \
    || { echo "SKIP: no tplcc/tplc/build tree"; exit 77; }
[ -f build/runtime-core/manifest.json ] \
    || { echo "SKIP: no runtime-core manifest"; exit 77; }

# --- v1: free-running counter exported at %QW0 -----------------------
cat > "$WORK/v1.st" <<'ST'
PROGRAM P
VAR
    cnt AT %QW0 : WORD;
END_VAR
cnt := cnt + 1;
END_PROGRAM
ST

# v2: same counter, plus an inserted variable BEFORE it in the layout
# (forces a real migration — offsets shift, byte-copy impossible)
cat > "$WORK/v2.st" <<'ST'
PROGRAM P
VAR
    inserted : DWORD := 16#DEADBEEF;
    cnt AT %QW0 : WORD;
    extra : INT := 42;
END_VAR
cnt := cnt + 1;
extra := extra + 1;
END_PROGRAM
ST

"$TPLCC" build "$WORK/v1.st" -o "$WORK/v1.tplc" >"$WORK/b1.log" 2>&1 \
    || { bad "v1 package build"; echo "== $pass pass, $fail fail"; exit 1; }
"$TPLCC" build "$WORK/v1.st" --monolith -o "$WORK/v1.tplx" >>"$WORK/b1.log" 2>&1 \
    && ok "v1 monolith build" \
    || { bad "v1 monolith build"; tail -3 "$WORK/b1.log";
         echo "== $pass pass, $fail fail"; exit 1; }
"$TPLCC" build "$WORK/v2.st" --monolith --change-against "$WORK/v1.tplc" \
    -o "$WORK/v2.tplx" >"$WORK/b2.log" 2>&1 \
    && ok "v2 monolith build (--change-against)" \
    || { bad "v2 monolith build"; tail -3 "$WORK/b2.log";
         echo "== $pass pass, $fail fail"; exit 1; }

# %QW0 = first two bytes of the out area; the image dump carries no
# content bytes, so read the shm directly (offset advertised in the
# dump header). od -tx2 on x86 renders the little-endian WORD as hex.
read_qw() {
    local off=$("$BUILD/tplc-image" dump $IMG 2>/dev/null \
        | awk '/^out_area/{print $3}')
    [ -n "$off" ] || return 1
    dd if="/dev/shm/${IMG#/}" bs=1 skip="$off" count=2 2>/dev/null \
        | od -An -tx2 | tr -d ' \n'
}

"$BUILD/tplc-image" create $IMG 64 64 >/dev/null

# --- generation 1: v1 boots cold, counter climbs ---------------------
"$WORK/v1.tplx" --image $IMG --packages "$WORK/pkg" --ctl $CTL --freeze "$WORK/handoff.bin" \
    >"$WORK/rt1.log" 2>&1 &
PLC=$!
for i in $(seq 1 60); do [ -S "$CTL" ] && break; sleep 0.1; done
[ -S "$CTL" ] || { bad "v1 boot (ctl socket)"; tail -5 "$WORK/rt1.log";
                   echo "== $pass pass, $fail fail"; exit 1; }
sleep 2
c1hex=$(read_qw)
c1=$((16#${c1hex#0x}))
[ "${c1:-0}" -gt 100 ] && ok "v1 counter free-runs (cnt=$c1)" \
    || bad "v1 counter free-runs (cnt=$c1 hex=${c1hex:-none})"

# --- explicit ctl freeze ---------------------------------------------
"$TPLC" ctl $CTL freeze "$WORK/handoff.bin" >/dev/null 2>&1 \
    && ok "ctl freeze accepted" \
    || bad "ctl freeze accepted"
sleep 0.3
[ -f "$WORK/handoff.bin" ] \
    && [ "$(head -c8 "$WORK/handoff.bin")" = "TPLCFRZ1" ] \
    && ok "freeze file written with TPLCFRZ1 magic" \
    || bad "freeze file written with TPLCFRZ1 magic"

# count at freeze time (roughly — the process keeps scanning)
cfreeze_hex=$(read_qw)
cfreeze=$((16#${cfreeze_hex#0x}))

# --- controlled shutdown (also exercises shutdown-freeze) ------------
kill "$PLC" 2>/dev/null
for i in $(seq 1 40); do kill -0 "$PLC" 2>/dev/null || break; sleep 0.1; done
kill -0 "$PLC" 2>/dev/null && bad "v1 exits on SIGTERM" \
    || ok "v1 exits on SIGTERM"
PLC=
grep -q "shutdown freeze" "$WORK/rt1.log" \
    && ok "shutdown freeze written automatically" \
    || bad "shutdown freeze written automatically"

"$BUILD/tplc-image" unlink $IMG >/dev/null 2>&1
"$BUILD/tplc-image" create $IMG 64 64 >/dev/null

# --- generation 2: SAME binary resumes — byte-copy handoff -----------
"$WORK/v1.tplx" --image $IMG --packages "$WORK/pkg" --ctl $CTL --freeze "$WORK/handoff.bin" \
    --resume "$WORK/handoff.bin" >"$WORK/rt2.log" 2>&1 &
PLC=$!
for i in $(seq 1 60); do [ -S "$CTL" ] && break; sleep 0.1; done
sleep 1
grep -q "state resumed.*byte-copy" "$WORK/rt2.log" \
    && ok "resume applied as byte-copy (same layout)" \
    || { bad "resume applied as byte-copy"; grep -i resume "$WORK/rt2.log" | head -2; }
c2hex=$(read_qw)
c2=$((16#${c2hex#0x}))
# the handoff count is a lower bound: a fresh boot would start at 0/1,
# a resumed one continues upward of the frozen value
[ "${c2:-0}" -ge "${cfreeze:-1000}" ] \
    && ok "counter continuity across process replacement ($cfreeze -> $c2)" \
    || bad "counter continuity across process replacement ($cfreeze -> $c2)"

# --- resume is one-shot: stop/start must NOT rewind ------------------
"$TPLC" ctl $CTL stop >/dev/null 2>&1
sleep 0.5
"$TPLC" ctl $CTL start >/dev/null 2>&1
sleep 1
c3hex=$(read_qw)
c3=$((16#${c3hex#0x}))
[ "${c3:-0}" -ge "${c2:-1000}" ] \
    && ok "stop/start does not re-resume ($c2 -> $c3, no rewind)" \
    || bad "stop/start does not re-resume ($c2 -> $c3 — REWIND)"

kill "$PLC" 2>/dev/null; sleep 0.5; PLC=

# --- generation 3: v2 resumes across a LAYOUT CHANGE -----------------
"$BUILD/tplc-image" unlink $IMG >/dev/null 2>&1
"$BUILD/tplc-image" create $IMG 64 64 >/dev/null
"$WORK/v2.tplx" --image $IMG --packages "$WORK/pkg" --ctl $CTL --freeze "$WORK/handoff.bin" \
    --resume "$WORK/handoff.bin" >"$WORK/rt3.log" 2>&1 &
PLC=$!
for i in $(seq 1 60); do [ -S "$CTL" ] && break; sleep 0.1; done
sleep 1
grep -q "state resumed.*migrated" "$WORK/rt3.log" \
    && ok "resume applied as MIGRATION (layout changed)" \
    || { bad "resume applied as MIGRATION"; grep -i "resume\|migrate" "$WORK/rt3.log" | head -3; }
c4hex=$(read_qw)
c4=$((16#${c4hex#0x}))
[ "${c4:-0}" -ge "${cfreeze:-1000}" ] \
    && ok "counter survives layout change ($cfreeze -> $c4 via MIGD)" \
    || bad "counter survives layout change ($cfreeze -> $c4)"

kill "$PLC" 2>/dev/null; sleep 0.5; PLC=

# --- corrupt freeze + --resume-required = rollback signal ------------
cp "$WORK/handoff.bin" "$WORK/corrupt.bin"
printf 'X' | dd of="$WORK/corrupt.bin" bs=1 seek=120 count=1 conv=notrunc 2>/dev/null
"$WORK/v1.tplx" --image $IMG --packages "$WORK/pkg" --ctl $WORK/x.ctl \
    --resume-required "$WORK/corrupt.bin" >"$WORK/rt4.log" 2>&1 &
PLC=$!
sleep 1.5
if kill -0 "$PLC" 2>/dev/null; then
    bad "corrupt freeze + --resume-required refuses boot (still running)"
else
    grep -q "resume required" "$WORK/rt4.log" \
        && ok "corrupt freeze + --resume-required refuses boot" \
        || bad "corrupt freeze + --resume-required refuses boot (no log line)"
fi
PLC=

# lenient mode with the same corrupt file must boot fresh instead
"$WORK/v1.tplx" --image $IMG --packages "$WORK/pkg" --ctl $CTL \
    --resume "$WORK/corrupt.bin" >"$WORK/rt5.log" 2>&1 &
PLC=$!
for i in $(seq 1 60); do [ -S "$CTL" ] && break; sleep 0.1; done
if [ -S "$CTL" ]; then
    grep -q "resume skipped" "$WORK/rt5.log" \
        && ok "lenient resume boots fresh on corrupt freeze" \
        || bad "lenient resume boots fresh on corrupt freeze"
else
    bad "lenient resume boots fresh on corrupt freeze (no boot)"
fi

echo "== $pass pass, $fail fail"
[ "$fail" -eq 0 ]
