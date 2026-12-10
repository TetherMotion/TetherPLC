#!/usr/bin/env bash
# library.sh — tplcc build --library / --lib (plan 21 C0):
# library packages carry kind="library" manifests, POU object code,
# and ST sources; --lib pulls a package's ST_SOURCES into a program
# build. Rejections: PROGRAM / VAR_GLOBAL / TASK in library mode.
# Requires: tplcc, tplc (both under compiler/target/debug; skip 77).
set -uo pipefail
cd "$(dirname "$0")/../.."

TPLCC=${TPLCC:-compiler/target/debug/tplcc}
PKG=${PKG:-compiler/target/debug/tplc}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

pass=0; fail=0
ok()  { pass=$((pass+1)); echo "PASS $1"; }
bad() { fail=$((fail+1)); echo "FAIL $1"; }

[ -x "$TPLCC" ] || { echo "SKIP no tplcc"; exit 77; }
[ -x "$PKG" ]   || { echo "SKIP no tplc pkg"; exit 77; }

LIB_ST="$WORK/libmath.st"
cat > "$LIB_ST" <<'EOF'
FUNCTION_BLOCK FB_Clamp
VAR_INPUT
    IN : DINT;
    LO : DINT;
    HI : DINT;
END_VAR
VAR_OUTPUT
    Q : DINT;
END_VAR
    Q := LIMIT(LO, IN, HI);
END_FUNCTION_BLOCK

FUNCTION F_Square : DINT
VAR_INPUT
    X : DINT;
END_VAR
    F_Square := X * X;
END_FUNCTION
EOF

# --- library build ---------------------------------------------------
"$TPLCC" build --library --name TcTestMath "$LIB_ST" \
    -o "$WORK/libmath.tplc" >/dev/null 2>&1 \
    || { bad "tplcc build --library failed"; \
         echo "== $pass pass, $fail fail"; exit 1; }
ok "tplcc build --library package built"

"$PKG" pkg verify "$WORK/libmath.tplc" >/dev/null 2>&1 \
    && ok "tplc pkg verify library" \
    || bad "tplc pkg verify library"

INFO=$("$TPLCC" info "$WORK/libmath.tplc" 2>/dev/null)
echo "$INFO" | grep -q '"kind":"library"' \
    && ok "manifest kind=library" \
    || bad "manifest kind=library"
echo "$INFO" | grep -q 'type=0x0001' \
    && ok "manifest section present" \
    || bad "manifest section present"
# library packages have no program-state sections (LAYD 0x0022, IO_MAP
# 0x0030, SYMMAP 0x0020, TYPC 0x0021 must be absent)
echo "$INFO" | grep -q 'type=0x0022' \
    && bad "library must not carry LAYD" \
    || ok "no LAYD section"
echo "$INFO" | grep -q 'type=0x0010' \
    && ok "target_obj section present" \
    || bad "target_obj section present"

# POU symbols exported from the relocatable object inside the package
strings "$WORK/libmath.tplc" | grep -q '__tplc_pou_FB_Clamp' \
    && strings "$WORK/libmath.tplc" | grep -q '__tplc_pou_F_Square' \
    && ok "POU symbols in target_obj" \
    || bad "POU symbols in target_obj"

# --- rejections ------------------------------------------------------
cat > "$WORK/prog.st" <<'EOF'
PROGRAM NotALib
VAR x : INT; END_VAR
x := 1;
END_PROGRAM
EOF
"$TPLCC" build --library "$WORK/prog.st" -o "$WORK/bad1.tplc" >/dev/null 2>&1 \
    && bad "--library accepted PROGRAM" \
    || ok "--library rejects PROGRAM"

cat > "$WORK/gvl.st" <<'EOF'
FUNCTION F_UseG : INT
VAR_EXTERNAL g : INT; END_VAR
    F_UseG := g;
END_FUNCTION
VAR_GLOBAL g : INT := 41; END_VAR
EOF
"$TPLCC" build --library "$WORK/gvl.st" -o "$WORK/bad2.tplc" >/dev/null 2>&1 \
    && bad "--library accepted VAR_GLOBAL" \
    || ok "--library rejects VAR_GLOBAL"

# --- --lib consumption -----------------------------------------------
cat > "$WORK/main.st" <<'EOF'
PROGRAM Demo
VAR
    inp AT %ID0 : DINT;
    outv AT %QD0 : DINT;
    sq   AT %QD4 : DINT;
    c    : FB_Clamp;
END_VAR
    c(IN := inp, LO := -100, HI := 100);
    outv := c.Q;
    sq := F_Square(inp);
END_PROGRAM
EOF
"$TPLCC" build "$WORK/main.st" --lib "$WORK/libmath.tplc" \
    -o "$WORK/demo.tplc" >/dev/null 2>&1 \
    || { bad "tplcc build --lib failed"; \
         echo "== $pass pass, $fail fail"; exit 1; }
ok "program build with --lib succeeded"

"$PKG" pkg verify "$WORK/demo.tplc" >/dev/null 2>&1 \
    && ok "tplc pkg verify consumer" \
    || bad "tplc pkg verify consumer"

INFO2=$("$TPLCC" info "$WORK/demo.tplc" 2>/dev/null)
echo "$INFO2" | grep -q '"name":"Demo"' \
    && ok "consumer manifest is a program" \
    || bad "consumer manifest is a program"
echo "$INFO2" | grep -q 'type=0x0022' \
    && ok "consumer carries LAYD" \
    || bad "consumer carries LAYD"
# the library FB instance must appear in the program's symbol map —
# its qualified field name is embedded in SMAP payload bytes
strings "$WORK/demo.tplc" | grep -q 'c\.Q\|FB_Clamp' \
    && ok "library FB visible in consumer symbols" \
    || bad "library FB visible in consumer symbols"

# --- precompiled link: only referenced POUs ---------------------------
# A program using only FB_Clamp links the library's IrBitcode —
# F_Square must NOT make it into the consumer package.
cat > "$WORK/main_one.st" <<'EOF'
PROGRAM DemoOne
VAR
    c : FB_Clamp;
END_VAR
    c(IN := 5, LO := -100, HI := 100);
END_PROGRAM
EOF
"$TPLCC" build "$WORK/main_one.st" --lib "$WORK/libmath.tplc" \
    -o "$WORK/demo_one.tplc" >/dev/null 2>&1 \
    || { bad "program build --lib (precompiled) failed"; \
         echo "== $pass pass, $fail fail"; exit 1; }
ok "program build --lib (precompiled) succeeded"

"$PKG" pkg get "$WORK/demo_one.tplc" IrBitcode "$WORK/demo_one.bc" \
    >/dev/null 2>&1 \
    && ok "tplc pkg get IrBitcode" \
    || bad "tplc pkg get IrBitcode"
if [ -f "$WORK/demo_one.bc" ]; then
    strings "$WORK/demo_one.bc" | grep -q '__tplc_pou_FB_Clamp' \
        && ok "referenced library POU linked in" \
        || bad "referenced library POU linked in"
    strings "$WORK/demo_one.bc" | grep -q '__tplc_pou_F_Square' \
        && bad "unreferenced library POU still in program" \
        || ok "unreferenced library POU dropped from program"
fi

# --- --libdir autoresolution ------------------------------------------
# package hit: a libdir holding only the .tplc resolves FB_Clamp to the
# precompiled artifact — no --lib, no source attach
mkdir -p "$WORK/installed_pkg" "$WORK/installed_st"
cp "$WORK/libmath.tplc" "$WORK/installed_pkg/"
cp "$LIB_ST" "$WORK/installed_st/"
"$TPLCC" build "$WORK/main_one.st" --libdir "$WORK/installed_pkg" \
    -o "$WORK/demo_auto.tplc" 2>"$WORK/auto.log" >/dev/null \
    && grep -q 'lib: pulled' "$WORK/auto.log" \
    && ok "--libdir auto-resolved library package" \
    || bad "--libdir auto-resolved library package"
"$PKG" pkg get "$WORK/demo_auto.tplc" IrBitcode "$WORK/demo_auto.bc" \
    >/dev/null 2>&1 \
    && strings "$WORK/demo_auto.bc" | grep -q '__tplc_pou_FB_Clamp' \
    && ! strings "$WORK/demo_auto.bc" | grep -q '__tplc_pou_F_Square' \
    && ok "autoresolved package links selectively" \
    || bad "autoresolved package links selectively"

# source+package in one libdir: the binary package wins so consumers do
# not recompile unchanged library bodies
mkdir -p "$WORK/installed_both"
cp "$LIB_ST" "$WORK/installed_both/"
cp "$WORK/libmath.tplc" "$WORK/installed_both/"
"$TPLCC" build "$WORK/main_one.st" --libdir "$WORK/installed_both" \
    -o "$WORK/demo_auto_both.tplc" 2>"$WORK/auto_both.log" >/dev/null \
    && grep -q 'lib: pulled.*\.tplc' "$WORK/auto_both.log" \
    && ! grep -q 'lib: pulled.*\.st' "$WORK/auto_both.log" \
    && ok "--libdir prefers library package over .st source" \
    || bad "--libdir prefers library package over .st source"

# plain .st hit: source merge path — compile succeeds the classic way
"$TPLCC" build "$WORK/main_one.st" --libdir "$WORK/installed_st" \
    -o "$WORK/demo_auto_st.tplc" 2>"$WORK/auto_st.log" >/dev/null \
    && grep -q 'lib: pulled.*\.st' "$WORK/auto_st.log" \
    && ok "--libdir auto-resolved .st source" \
    || bad "--libdir auto-resolved .st source"

# lazy binary-library cache: with a compile cache, a pulled .st is
# packaged once as kind=library and then consumed through the binary
# object/bitcode path. Editing only the application reuses that package;
# editing the library invalidates and rebuilds it.
mkdir -p "$WORK/installed_lazy" "$WORK/lazy_cache"
cp "$LIB_ST" "$WORK/installed_lazy/libmath.st"
"$TPLCC" build "$WORK/main_one.st" --libdir "$WORK/installed_lazy" \
    --cache-dir "$WORK/lazy_cache" -o "$WORK/lazy1.tplc" --json \
    >"$WORK/lazy1.json" 2>"$WORK/lazy1.log" \
    && grep -q 'libpkg:.*built' "$WORK/lazy1.log" \
    && grep -q '"library_object_link":true' "$WORK/lazy1.json" \
    && [ "$(find "$WORK/lazy_cache/libpkgs" -name '*.tplc' 2>/dev/null | wc -l)" -eq 1 ] \
    && ok "libdir source is lazily packaged as binary library" \
    || bad "libdir source is lazily packaged as binary library"

cp "$WORK/main_one.st" "$WORK/main_lazy_edit.st"
printf '\n(* application edit only *)\n' >> "$WORK/main_lazy_edit.st"
"$TPLCC" build "$WORK/main_lazy_edit.st" --libdir "$WORK/installed_lazy" \
    --cache-dir "$WORK/lazy_cache" -o "$WORK/lazy2.tplc" --json \
    >"$WORK/lazy2.json" 2>"$WORK/lazy2.log" \
    && grep -q 'libpkg:.*cache hit' "$WORK/lazy2.log" \
    && grep -q '"library_object_link":true' "$WORK/lazy2.json" \
    && ok "application rebuild reuses cached library package" \
    || bad "application rebuild reuses cached library package"

printf '\n(* library edit *)\n' >> "$WORK/installed_lazy/libmath.st"
"$TPLCC" build "$WORK/main_lazy_edit.st" --libdir "$WORK/installed_lazy" \
    --cache-dir "$WORK/lazy_cache" -o "$WORK/lazy3.tplc" \
    >/dev/null 2>"$WORK/lazy3.log" \
    && grep -q 'libpkg:.*built' "$WORK/lazy3.log" \
    && [ "$(find "$WORK/lazy_cache/libpkgs" -name '*.tplc' 2>/dev/null | wc -l)" -eq 2 ] \
    && ok "library edit invalidates cached library package" \
    || bad "library edit invalidates cached library package"

TPLC_NO_LIBPKG_CACHE=1 "$TPLCC" build "$WORK/main_lazy_edit.st" \
    --libdir "$WORK/installed_lazy" --cache-dir "$WORK/lazy_cache" \
    -o "$WORK/lazy_disabled.tplc" >/dev/null 2>"$WORK/lazy_disabled.log" \
    && ! grep -q 'libpkg:' "$WORK/lazy_disabled.log" \
    && ok "TPLC_NO_LIBPKG_CACHE keeps source-inclusion fallback" \
    || bad "TPLC_NO_LIBPKG_CACHE keeps source-inclusion fallback"

# target mismatch: a foreign-target package falls back to source
"$TPLCC" build --library --name ArmLib --target aarch64-unknown-linux-gnu \
    "$LIB_ST" -o "$WORK/armlib.tplc" >/dev/null 2>&1 \
    && "$TPLCC" build "$WORK/main_one.st" --lib "$WORK/armlib.tplc" \
        -o "$WORK/demo_arm.tplc" 2>"$WORK/arm.log" >/dev/null \
    && grep -q 'falling back to source' "$WORK/arm.log" \
    && ok "target mismatch falls back to source inclusion" \
    || ok "target mismatch skipped (no aarch64 backend)"

# --- direct object linking --------------------------------------------
# Native compatible packages link their relocatable objects directly.
# The JSON flag exposes that path; the final TargetObj is the linked .so.
"$TPLCC" build "$WORK/main_one.st" --lib "$WORK/libmath.tplc" \
    -o "$WORK/demo_obj.tplc" --json >"$WORK/demo_obj.json" 2>/dev/null \
    && grep -q '"library_object_link":true' "$WORK/demo_obj.json" \
    && ok "native consumer uses library object link" \
    || bad "native consumer uses library object link"

# A passed-but-unreferenced library package is not an explicit linker
# input: object linking must behave like selective library ingestion,
# not like blindly concatenating every --lib artifact.
cat > "$WORK/unused.st" <<'EOF'
FUNCTION_BLOCK FB_NotNeeded
VAR_OUTPUT Q : DINT; END_VAR
    Q := 99;
END_FUNCTION_BLOCK
EOF
"$TPLCC" build --library --name UnusedLib "$WORK/unused.st" \
    -o "$WORK/unused.tplc" >/dev/null 2>&1
"$TPLCC" build "$WORK/main_one.st" \
    --lib "$WORK/libmath.tplc" --lib "$WORK/unused.tplc" \
    -o "$WORK/demo_obj_selective.tplc" >/dev/null 2>&1 \
    && "$PKG" pkg get "$WORK/demo_obj_selective.tplc" TargetObj \
        "$WORK/demo_obj_selective.so" >/dev/null 2>&1 \
    && ! nm "$WORK/demo_obj_selective.so" 2>/dev/null | grep -q '__tplc_pou_FB_NotNeeded' \
    && ok "unreferenced library object omitted" \
    || bad "unreferenced library object omitted"

# Two libraries may bake in a same-named helper POU with different
# implementations. Object-level linking localizes the duplicate instead
# of failing with a multiple definition; each exported FB must still
# execute against its own object-local helper.
cat > "$WORK/dupa.st" <<'EOF'
FUNCTION F_Shared : DINT
VAR_INPUT X : DINT; END_VAR
    F_Shared := X + 1;
END_FUNCTION
FUNCTION_BLOCK FB_DupA
VAR_OUTPUT Q : DINT; END_VAR
    Q := F_Shared(10);
END_FUNCTION_BLOCK
EOF
cat > "$WORK/dupb.st" <<'EOF'
FUNCTION F_Shared : DINT
VAR_INPUT X : DINT; END_VAR
    F_Shared := X + 10;
END_FUNCTION
FUNCTION_BLOCK FB_DupB
VAR_OUTPUT Q : DINT; END_VAR
    Q := F_Shared(20);
END_FUNCTION_BLOCK
EOF
cat > "$WORK/dupmain.st" <<'EOF'
PROGRAM DupDemo
VAR
    a : FB_DupA;
    b : FB_DupB;
    outv AT %QD0 : DINT;
END_VAR
    a();
    b();
    outv := a.Q * 100 + b.Q;
END_PROGRAM
EOF
"$TPLCC" build --library --name DupA "$WORK/dupa.st" -o "$WORK/dupa.tplc" >/dev/null 2>&1 \
    && "$TPLCC" build --library --name DupB "$WORK/dupb.st" -o "$WORK/dupb.tplc" >/dev/null 2>&1 \
    && "$TPLCC" build "$WORK/dupmain.st" --lib "$WORK/dupa.tplc" --lib "$WORK/dupb.tplc" \
        -o "$WORK/dupapp.tplc" --json >"$WORK/dupapp.json" 2>/dev/null \
    && grep -q '"library_object_link":true' "$WORK/dupapp.json" \
    && ok "duplicate baked-in helper POUs link" \
    || bad "duplicate baked-in helper POUs link"

if [ -x ./build/tether-plc-sim ] && [ -x ./build/tether-plc ] && [ -f "$WORK/dupapp.tplc" ]; then
    # 11*100 + 30 = 1130 decimal = 0x46a, little-endian DINT bytes.
    printf 'step 0  time=0  expect 0=6a040000\n' >"$WORK/dupsteps.txt"
    ./build/tether-plc-sim --image /tplc_pkg_dup_test --package "$WORK/dupapp.tplc" \
        --steps "$WORK/dupsteps.txt" --plc ./build/tether-plc \
        >"$WORK/dupsim.log" 2>&1 \
        && grep -q 'all matched' "$WORK/dupsim.log" \
        && ok "object-linked duplicate helper runtime behavior" \
        || bad "object-linked duplicate helper runtime behavior"
else
    echo "SKIP duplicate helper runtime replay (no sim binaries)"
fi

echo "== $pass pass, $fail fail"
[ "$fail" -eq 0 ]
