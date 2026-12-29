#!/usr/bin/env bash
# Project build artifacts must carry the project name, not a shared
# `app.tplc`: two projects built from the same checkout must not look
# like the same program.  `tplc sim` compiles the manifest sources and
# exits deterministically, so it is the cheapest end-to-end probe.
set -uo pipefail
cd "$(dirname "$0")/../.."

BUILD=${BUILD:-build}
TPLC=${TPLC:-./compiler/target/debug/tplc}
[ -x "$TPLC" ] || TPLC=./compiler/target/release/tplc
[ -x "$TPLC" ] || { echo "SKIP no tplc"; exit 77; }
[ -x "$BUILD/tether-plc-sim" ] || { echo "SKIP no $BUILD/tether-plc-sim"; exit 77; }
[ -x "$BUILD/tether-plc" ] || { echo "SKIP no $BUILD/tether-plc"; exit 77; }
# `tplc sim` shells out to tplcc, which needs LLVM 21 — lanes without it
# must skip rather than fail on the missing tool.
TPLCC=${TPLCC:-./compiler/target/release/tplcc}
[ -x "$TPLCC" ] || TPLCC=./compiler/target/debug/tplcc
{ [ -x "$TPLCC" ] || command -v tplcc >/dev/null 2>&1; } \
    || { echo "SKIP no tplcc (needs LLVM 21)"; exit 77; }
TPLC=$(realpath "$TPLC")

W=$(mktemp -d)
NAME="MyProject$$"
IMG="/tplc-$NAME-sim"
cleanup() {
    [ -x "$BUILD/tplc-image" ] && "$BUILD/tplc-image" unlink "$IMG" >/dev/null 2>&1 || true
    rm -rf "$W"
}
trap cleanup EXIT

PROJ=$W/$NAME
mkdir -p "$PROJ/.tplc"
cat > "$PROJ/main.st" <<'EOF'
PROGRAM Main
END_PROGRAM
EOF
printf '{"version":1,"name":"%s","sources":["main.st"],"imageIn":8,"imageOut":8}\n' "$NAME" \
    > "$PROJ/.tplc/project.json"
printf 'step 0 time=0\n' > "$W/steps.txt"

if ! (cd "$PROJ" && "$TPLC" sim --steps "$W/steps.txt" >"$W/sim.log" 2>&1); then
    echo "FAIL: tplc sim failed"
    cat "$W/sim.log"
    exit 1
fi

[ -f "$PROJ/build/$NAME.tplc" ] \
    || { echo "FAIL: build/$NAME.tplc missing"; find "$PROJ/build" -maxdepth 1 -type f -printf '%f\n' 2>/dev/null | sort; exit 1; }
[ ! -e "$PROJ/build/app.tplc" ] \
    || { echo "FAIL: legacy build/app.tplc still produced"; exit 1; }
echo "PASS project artifact is build/$NAME.tplc"
