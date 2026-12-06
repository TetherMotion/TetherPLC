#!/usr/bin/env bash
# ha_autoresolve_compile.sh — compile-level regression for library
# autoresolution (--libdir): programs referencing library FBs must
# compile without the user merging or ordering anything by hand.
#
# Regression background: the MIR layout pass used to lay out FB types
# in declaration order and panic("unknown FB type") on forward
# references. Autoresolution appends sources in pull order — dependent
# before dependency — so `FB_HaEntity` (which embeds FB_HaBridge) hit
# exactly that panic for any program compiled through tplc serve or
# `tplcc build --libdir`.
#
# Skips (77) when tplcc is missing.
set -u
cd "$(dirname "$0")/../.."
TPLCC=${TPLCC:-compiler/target/debug/tplcc}
[ -x "$TPLCC" ] || { echo "tplcc missing: $TPLCC" >&2; exit 77; }
pass=0; fail=0
ok()  { echo "PASS $1"; pass=$((pass+1)); }
bad() { echo "FAIL $1"; fail=$((fail+1)); }

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

# the libdir set `tplc serve` passes: one per domain directory
LIBDIRS=""
for d in libraries/*/; do LIBDIRS="$LIBDIRS --libdir ${d%/}"; done

prog() { cat > "$WORK/$1.st"; }

# compile test helper: asserts no panic, clean exit, package written
compile_ok() { # <name> <srcdirs...>
  local name="$1"; shift
  local out log
  out="$WORK/$name.tplc"; log="$WORK/$name.log"
  if "$TPLCC" build "$WORK/$name.st" -o "$out" $LIBDIRS >"$log" 2>&1 \
     && [ -s "$out" ] && ! grep -q "panicked" "$log"; then
    ok "$name"
  else
    bad "$name — $(grep -m1 -o 'panicked.*' "$log" || tail -1 "$log")"
  fi
}

# 1. THE user repro: a single HA entity input, nothing else.
prog entity <<'EOF'
PROGRAM Main
VAR
    sw : FB_HaEntity;
    outv : BOOL;
END_VAR
sw();
outv := sw.OutBVal;
END_PROGRAM
EOF
compile_ok entity

# 2. bridge used directly (multi-signal style)
prog bridge <<'EOF'
PROGRAM Main
VAR
    br : FB_HaBridge;
END_VAR
br();
END_PROGRAM
EOF
compile_ok bridge

# 3. the REST/API entity shape
prog apient <<'EOF'
PROGRAM Main
VAR
    a : FB_HaApiEntity;
END_VAR
a();
END_PROGRAM
EOF
compile_ok apient

# 4. the sync (MQTT-first/REST-fallback) shape
prog sync <<'EOF'
PROGRAM Main
VAR
    s : FB_HaSync;
END_VAR
s();
END_PROGRAM
EOF
compile_ok sync

# 5. a realistic multi-block program: several entities + a bridge —
#    many nested dep chains at once, worst-case pull ordering
prog multi <<'EOF'
PROGRAM Main
VAR
    kitchen : FB_HaEntity;
    hallway : FB_HaEntity;
    setpoint : FB_HaEntity;
    group : FB_HaBridge;
    lamp : BOOL;
END_VAR
kitchen();
hallway();
setpoint();
group();
lamp := kitchen.OutBVal;
END_PROGRAM
EOF
compile_ok multi

# 6. dependent-before-dependency manual merge — ordering regression in
#    its purest form: entity source textually precedes bridge source.
cat libraries/homeassistant/ha_entity.st > "$WORK/ordered.st"
cat libraries/homeassistant/ha_bridge.st >> "$WORK/ordered.st"
cat >> "$WORK/ordered.st" <<'EOF'
PROGRAM Main
VAR
    sw : FB_HaEntity;
END_VAR
sw();
END_PROGRAM
EOF
compile_ok ordered

# 7. mqtt library blocks through autoresolution (other domain)
prog mqtt <<'EOF'
PROGRAM Main
VAR
    tx : FB_MqttTx;
    rx : FB_MqttRx;
END_VAR
tx();
rx();
END_PROGRAM
EOF
compile_ok mqtt

# 8. tempctrl library (deep internal dependency chains)
prog tempctrl <<'EOF'
PROGRAM Main
VAR
    hm : FB_AtcHourMeter;
    alm : FB_AtcAlarm;
END_VAR
hm();
alm();
END_PROGRAM
EOF
compile_ok tempctrl

# 9. reverse-order concatenation of ALL ha sources — maximal disorder
for f in ha_sync ha_entity ha_api ha_bridge; do
  cat "libraries/homeassistant/$f.st" >> "$WORK/allrev.st"
done
cat >> "$WORK/allrev.st" <<'EOF'
PROGRAM Main
VAR
    a : FB_HaEntity;
    b : FB_HaSync;
END_VAR
a();
b();
END_PROGRAM
EOF
compile_ok allrev

# 10. a genuinely unknown FB must NEVER panic the compiler — a clean
#     diagnostic and a nonzero exit is the contract.
prog unknown <<'EOF'
PROGRAM Main
VAR
    x : FB_DoesNotExist;
END_VAR
x();
END_PROGRAM
EOF
ulog="$WORK/unknown.log"
"$TPLCC" build "$WORK/unknown.st" -o "$WORK/u.tplc" $LIBDIRS >"$ulog" 2>&1
uex=$?
if grep -q "panicked" "$ulog"; then
  bad "unknown — compiler panicked instead of diagnosing"
elif [ $uex -ne 0 ]; then
  ok "unknown"
else
  bad "unknown — compile of undeclared FB type succeeded?!"
fi

echo "== $pass pass, $fail fail"
[ $fail -eq 0 ]
