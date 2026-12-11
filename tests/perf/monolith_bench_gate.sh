#!/usr/bin/env bash
# monolith_bench_gate.sh — compile-time budget gate for monolithic
# builds (debug compiler, this-machine baselines):
#
#   trivial monolith, cache-miss : <= 1500 ms wall  (measured ~260-310)
#   cache-hit re-publish         : <=  300 ms wall  (measured ~20-30)
#   monolith increment vs package: <=  800 ms        (measured ~170)
#
# The budgets encode the architecture invariant: project builds never
# recompile runtime C++ — the only added cost is the final link. A
# regression here means someone broke the runtime-core reuse or the
# monolith cache key. Margins are load-tolerant (~5x) because ctest -j8
# inflates wall times; the signal this gates (recompiling runtime C++
# per project) is a 10-50x regression and trips any of these.
set -u
cd "$(dirname "$0")/../.."

TPLCC=${TPLCC:-./compiler/target/debug/tplcc}
pass=0; fail=0
ok()  { echo "PASS $1"; pass=$((pass+1)); }
bad() { echo "FAIL $1"; fail=$((fail+1)); }

[ -x "$TPLCC" ] || { echo "SKIP: no tplcc"; exit 77; }
[ -f build/runtime-core/manifest.json ] \
    || { echo "SKIP: no runtime-core (make_runtime_core.py)"; exit 77; }
command -v python3 >/dev/null || { echo "SKIP: no python3"; exit 77; }

W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
cp tests/perf/compile/trivial.st "$W/v.st"

python3 - "$TPLCC" "$W" <<'PY'
import subprocess, sys, time, statistics

tplcc, w = sys.argv[1], sys.argv[2]
src = f"{w}/v.st"

def build(out, monolith):
    t = time.perf_counter()
    args = [tplcc, "build", src, "-o", out] + (["--monolith"] if monolith else [])
    r = subprocess.run(args, capture_output=True)
    ms = (time.perf_counter() - t) * 1000.0
    if r.returncode != 0:
        print(f"FAIL build failed: {r.stderr.decode()[:200]}")
        sys.exit(1)
    return ms

# warm the compile caches so we measure steady-state, not first-touch
build(f"{w}/warm.tplc", False)
build(f"{w}/warm.tplx", True)

# artifact shape (acceptance matrix row): the monolith ships stripped
# — the symtab is ~half the bytes and the runtime-core carries no
# debug info anyway. Budget 10 MiB for the trivial program (measured
# ~7.4): catches runtime-core bloat regressions (accidental static
# deps, debug sections creeping back in) with load-independent margin.
import os, re
sz = os.path.getsize(f"{w}/warm.tplx")
file_out = subprocess.run(["file", f"{w}/warm.tplx"],
                          capture_output=True).stdout.decode()
artifact_fail = []
if sz <= 10 * 1024 * 1024:
    print(f"PASS artifact size {sz} <= 10 MiB budget (stripped)")
else:
    print(f"FAIL artifact size {sz} over 10 MiB budget")
    artifact_fail.append(f"size {sz} > 10 MiB")
if "not stripped" not in file_out:
    print("PASS artifact ships stripped")
else:
    print("FAIL artifact ships stripped")
    artifact_fail.append("not stripped")
if artifact_fail:
    sys.exit(1)

# cache-hit republish: same input twice in a row
hits = [build(f"{w}/hit{i}.tplx", True) for i in range(3)]
hit_med = statistics.median(hits)

# cache-miss: mutate a comment each round — same logic, new content hash
misses = []
pkg = []
for i in range(3):
    with open(src, "w") as f:
        f.write(open(f"tests/perf/compile/trivial.st").read() + f"\n// v{i}\n")
    misses.append(build(f"{w}/m{i}.tplx", True))
    pkg.append(build(f"{w}/p{i}.tplc", False))
miss_med = statistics.median(misses)
pkg_med = statistics.median(pkg)
incr = miss_med - pkg_med

print(f"cache-hit median   {hit_med:7.1f} ms   (budget 300)")
print(f"cache-miss median  {miss_med:7.1f} ms   (budget 1500)")
print(f"package median     {pkg_med:7.1f} ms")
print(f"monolith increment {incr:7.1f} ms   (budget 800)")

fails = []
if hit_med > 300: fails.append(f"cache-hit {hit_med:.0f}ms > 300ms")
if miss_med > 1500: fails.append(f"cache-miss {miss_med:.0f}ms > 1500ms")
if incr > 800: fails.append(f"increment {incr:.0f}ms > 800ms")
if fails:
    for f in fails: print(f"FAIL {f}")
    sys.exit(1)
print("PASS all compile-time budgets met")
PY
rc=$?
[ $rc -eq 0 ] && ok "monolith compile-time budgets" || bad "monolith compile-time budgets"

echo "== $pass pass, $fail fail"
[ "$fail" -eq 0 ]
