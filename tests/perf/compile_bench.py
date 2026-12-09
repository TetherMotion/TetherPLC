#!/usr/bin/env python3
"""Compile-time benchmark harness for tplcc.

Not a correctness gate: host timing is noisy. The harness emits stable,
machine-readable JSON so runs can be compared before/after compiler work.
"""
import argparse
import json
import os
from pathlib import Path
import statistics
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[2]


def write_string_eq(path: Path, count: int) -> Path:
    body = "".join("    eq := a = b;\n" for _ in range(count))
    path.write_text(
        "PROGRAM Main\n"
        "VAR\n"
        "    a : STRING[255];\n"
        "    b : STRING[255];\n"
        "    eq : BOOL;\n"
        "END_VAR\n"
        f"{body}"
        "END_PROGRAM\n"
    )
    return path


def run_case(tplcc: Path, name: str, args: list[str], iterations: int, cwd: Path):
    rows = []
    for it in range(iterations):
        start = time.perf_counter()
        proc = subprocess.run(
            [str(tplcc), *args],
            cwd=cwd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        wall_ms = (time.perf_counter() - start) * 1000.0
        try:
            report = json.loads(proc.stdout.strip().splitlines()[0]) if proc.stdout.strip() else {}
        except Exception as exc:
            report = {"parse_error": str(exc)}
        if proc.returncode != 0 or not report.get("ok", False):
            return {
                "name": name,
                "error": {
                    "exit": proc.returncode,
                    "stdout": proc.stdout[-2000:],
                    "stderr": proc.stderr[-2000:],
                    "report": report,
                },
            }
        rows.append(
            {
                "iteration": it,
                "wall_ms": wall_ms,
                "compiler_ms": report.get("timings_ms", {}).get("total"),
                "timings_ms": report.get("timings_ms", {}),
            }
        )

    def mean(key):
        vals = [r[key] for r in rows if r[key] is not None]
        return statistics.mean(vals) if vals else None

    stage_names = sorted({k for r in rows for k in r["timings_ms"]})
    stages = {}
    for stage in stage_names:
        vals = [r["timings_ms"].get(stage) for r in rows]
        vals = [v for v in vals if isinstance(v, (int, float))]
        if vals:
            stages[stage] = statistics.mean(vals)
    return {
        "name": name,
        "iterations": iterations,
        "wall_ms": mean("wall_ms"),
        "compiler_ms": mean("compiler_ms"),
        "min_wall_ms": min(r["wall_ms"] for r in rows),
        "max_wall_ms": max(r["wall_ms"] for r in rows),
        "stages_ms": stages,
        "runs": rows,
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--tplcc", default=str(ROOT / "compiler/target/debug/tplcc"))
    ap.add_argument("--iterations", "-n", type=int, default=3)
    ap.add_argument("--out", default=None, help="artifact directory (default: temporary)")
    ap.add_argument("--full", action="store_true", help="include the multi-second HA library/application cases")
    ap.add_argument("--json-out", default=None, help="write complete results JSON here")
    args = ap.parse_args()

    tplcc = Path(args.tplcc)
    if not tplcc.is_file():
        print(f"missing tplcc: {tplcc}", file=sys.stderr)
        return 77
    if args.out:
        out = Path(args.out)
        out.mkdir(parents=True, exist_ok=True)
        cleanup = None
    else:
        import tempfile

        cleanup = tempfile.TemporaryDirectory(prefix="tplc_compile_bench_")
        out = Path(cleanup.name)

    trivial = ROOT / "tests/perf/compile/trivial.st"
    eq10 = write_string_eq(out / "string_eq10.st", 10)
    results = []
    cases = [
        (
            "trivial-check",
            ["check", str(trivial), "--json", "--time"],
        ),
        (
            "trivial-build",
            ["build", str(trivial), "--json", "--time", "-o", str(out / "trivial.tplc")],
        ),
        (
            "string-eq10-build",
            ["build", str(eq10), "--json", "--time", "-o", str(out / "string_eq10.tplc")],
        ),
        (
            "atc-library-build",
            [
                "build",
                "--library",
                "--name",
                "atc",
                str(ROOT / "libraries/tempctrl/atc_tempctrl.st"),
                "--json",
                "--time",
                "-o",
                str(out / "atc.tplc"),
            ],
        ),
    ]
    for name, cmd in cases:
        results.append(run_case(tplcc, name, cmd, args.iterations, ROOT))

    if args.full:
        ha_lib = out / "ha_bridge.tplc"
        r = run_case(
            tplcc,
            "ha-bridge-library-build",
            [
                "build",
                "--library",
                "--name",
                "ha_bridge",
                str(ROOT / "libraries/homeassistant/ha_bridge.st"),
                "--json",
                "--time",
                "-o",
                str(ha_lib),
            ],
            args.iterations,
            ROOT,
        )
        results.append(r)
        if "error" not in r and ha_lib.exists() and (out / "atc.tplc").exists():
            results.append(
                run_case(
                    tplcc,
                    "ha-demo-application-build",
                    [
                        "build",
                        str(ROOT / "examples/ha_demo.st"),
                        "--lib",
                        str(ha_lib),
                        "--lib",
                        str(out / "atc.tplc"),
                        "--task-period-ns",
                        "100000000",
                        "--json",
                        "--time",
                        "-o",
                        str(out / "ha_demo.tplc"),
                    ],
                    args.iterations,
                    ROOT,
                )
            )

    summary = {
        "schema": "tplc.compile-bench.v1",
        "tplcc": str(tplcc),
        "cwd": str(ROOT),
        "iterations": args.iterations,
        "full": args.full,
        "cases": results,
    }
    text = json.dumps(summary, indent=2, sort_keys=True)
    if args.json_out:
        Path(args.json_out).write_text(text + "\n")

    print(f"{'case':34s} {'wall_ms':>10s} {'compiler_ms':>11s} {'min_ms':>10s}")
    for r in results:
        if "error" in r:
            print(f"{r['name']:34s} {'ERROR':>10s}")
        else:
            print(f"{r['name']:34s} {r['wall_ms']:10.3f} {r['compiler_ms']:11.3f} {r['min_wall_ms']:10.3f}")
    if args.json_out:
        print(f"wrote {args.json_out}")
    if cleanup is not None:
        cleanup.cleanup()
    return 1 if any("error" in r for r in results) else 0


if __name__ == "__main__":
    raise SystemExit(main())
