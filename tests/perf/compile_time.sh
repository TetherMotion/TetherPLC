#!/usr/bin/env bash
# Compile-time benchmark harness (evidence tool, not a ctest gate).
# Usage: tests/perf/compile_time.sh [--full] [compile_bench.py args…]
set -uo pipefail
cd "$(dirname "$0")/../.."
TPLCC=${TPLCC:-./compiler/target/debug/tplcc}
[ -x "$TPLCC" ] || { echo "SKIP: no tplcc at $TPLCC"; exit 77; }
python3 tests/perf/compile_bench.py --tplcc "$TPLCC" "$@"
