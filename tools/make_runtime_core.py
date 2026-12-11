#!/usr/bin/env python3
"""Generate the link manifest consumed by `tplcc build --emit monolith`.

The runtime core deliberately reuses objects and archives produced by the
normal CMake build.  PLC project builds must never recompile Tether or the
C++ runtime; they only invoke the final linker with this manifest.
"""
import argparse
import json
import os
import shlex
import shutil
import hashlib
import sys
import time
from pathlib import Path

TETHER_LIBS = [
    "device_drivers",
    "cia_profiles",
    "fsoe",
    "modbus",
    "automation",
    "ethercat_master",
    "ethercat_common",
    "hal",
    "common",
]


def shell_split_linktxt(text: str):
    # CMake link.txt is one shell command line.  shlex handles the quoting
    # CMake emits for object paths containing spaces.
    return shlex.split(text)


def is_fileish(arg: str) -> bool:
    return (arg.endswith(".o") or arg.endswith(".a") or arg.endswith(".so")
            or ".so." in arg)


def sha256_file(path: Path, h=None):
    hh = h or hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            hh.update(chunk)
    return hh


def fingerprint_inputs(linker: str, args_list):
    """Strong content identity for the immutable runtime-core linkset."""
    h = hashlib.sha256()
    h.update(b"tplc.runtime-core.inputs.v1\0")
    lp = Path(linker)
    if lp.is_file():
        h.update(str(lp).encode() + b"\0")
        sha256_file(lp, h)
    mold = shutil.which("mold")
    if mold and Path(mold).is_file():
        h.update(b"mold\0")
        sha256_file(Path(mold), h)
    for a in args_list:
        if is_fileish(a) and os.path.isabs(a):
            p = Path(a)
            if p.is_file():
                h.update(str(p).encode() + b"\0")
                sha256_file(p, h)
    return h.hexdigest()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", default="build", help="TetherPLC CMake build tree")
    ap.add_argument("--tether-static", default="Tether/build-runtime",
                    help="Tether static-component build tree")
    ap.add_argument("--out", default=None, help="output directory (default BUILD/runtime-core)")
    ap.add_argument("--keep-debug", action="store_true",
                    help="do not strip debug data in monolith links")
    args = ap.parse_args()

    build = Path(args.build).resolve()
    tether_static = Path(args.tether_static).resolve()
    out = Path(args.out).resolve() if args.out else build / "runtime-core"
    linktxt = build / "CMakeFiles" / "tether-plc.dir" / "link.txt"
    if not linktxt.is_file():
        print(f"error: {linktxt} not found — build tether-plc first", file=sys.stderr)
        return 2

    raw = shell_split_linktxt(linktxt.read_text())
    if not raw:
        print("error: empty link.txt", file=sys.stderr)
        return 2

    linker = raw[0]
    args0 = raw[1:]
    cleaned = []
    tether_shared = []
    i = 0
    while i < len(args0):
        a = args0[i]
        if a == "-o":
            i += 2
            continue
        if a.startswith("-Wl,--copy-dt-needed-entries"):
            i += 1
            continue
        if a.startswith("-Wl,--dependency-file"):
            i += 1
            continue
        if a.startswith("-Wl,-rpath"):
            # No Tether shared-library rpath is needed in a monolith.
            i += 1
            continue
        # libiec61850 is intentionally out-of-process for now (GPLv3).
        if "libiec61850" in a or ("/hal/libhal.a" in a):
            i += 1
            continue
        base = os.path.basename(a)
        if base.startswith("libtether_") and base.endswith("_shared.so"):
            tether_shared.append(a)
            i += 1
            continue
        cleaned.append(a)
        i += 1

    # Convert build-tree-relative inputs to absolute paths.  Compiler flags
    # and -lfoo arguments remain untouched.
    absargs = []
    for a in cleaned:
        if is_fileish(a) and not os.path.isabs(a) and not a.startswith("-"):
            p = (build / a).resolve()
            absargs.append(str(p))
        else:
            absargs.append(a)

    # Prefer the static Tether component archives.  Missing optional
    # components are skipped; archive extraction means unused components do
    # not necessarily contribute code, but essential archives are validated
    # below.
    static_libs = []
    missing = []
    for name in TETHER_LIBS:
        p = tether_static / "lib" / f"libtether_{name}_static.a"
        if p.is_file():
            static_libs.append(p)
        else:
            missing.append(name)

    essential = {"automation", "common"}
    # EtherCAT components are essential when the runtime objects were built
    # with TPLC_ENABLE_ECMASTER.  Detect the object rather than guessing
    # from configuration; a missing archive produces a clear error here.
    ec_obj = any("ecmaster.cpp.o" in a for a in absargs)
    if ec_obj:
        essential.update({"ethercat_master", "ethercat_common", "hal"})
    missing_essential = sorted(essential & set(missing))
    if missing_essential:
        print("error: missing essential Tether static archives: "
              + ", ".join(missing_essential), file=sys.stderr)
        print(f"       build them in {tether_static} first", file=sys.stderr)
        return 2

    # Insert Tether archives as a group at the first point their shared
    # versions appeared in the original link.  Object/archive inputs before
    # this point (notably libtplc_host.a) may reference them.
    insert_at = len(absargs)
    for idx, a in enumerate(absargs):
        if a.startswith("libtplc_host") or a.endswith("libtplc_host.a"):
            insert_at = idx + 1
            break
    group = []
    if static_libs:
        group.append("-Wl,--start-group")
        group.extend(str(p) for p in static_libs)
        group.append("-Wl,--end-group")

    final_args = absargs[:insert_at] + group + absargs[insert_at:]

    # Linker selection: mold is dramatically faster for the large static
    # Tether input than either bfd or lld in measurements on this project.
    mold = shutil.which("mold")
    prefix = []
    if mold:
        prefix.append("-fuse-ld=mold")
    else:
        print("warning: mold not found; falling back to the compiler default linker",
              file=sys.stderr)
    if not args.keep_debug:
        # Runtime-core debug information is useful to developers but should
        # not multiply every PLC artifact by tens/hundreds of MB.
        prefix.append("-Wl,--strip-debug")
    prefix.extend(["-Wl,--gc-sections", "-Wl,-z,noexecstack"])

    final_args = prefix + final_args

    missing_inputs = []
    for a in final_args:
        if is_fileish(a) and os.path.isabs(a) and not Path(a).exists():
            missing_inputs.append(a)
    if missing_inputs:
        print("error: runtime-core inputs do not exist:", file=sys.stderr)
        for a in missing_inputs[:20]:
            print(f"  {a}", file=sys.stderr)
        return 2

    inputs_sha256 = fingerprint_inputs(linker, final_args)

    out.mkdir(parents=True, exist_ok=True)
    manifest = {
        "schema": "tplc.runtime-core.v1",
        "created_unix": int(time.time()),
        "linker": linker,
        "args": final_args,
        "inputs_sha256": inputs_sha256,
        "build_dir": str(build),
        "tether_static_dir": str(tether_static),
        "features": {
            "ethercat": ec_obj,
            "iec61850": "external-helper",
            "debug_stripped": not args.keep_debug,
            "tether_components": [p.name for p in static_libs],
        },
    }
    (out / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    # Human/ld-readable response copy.  Paths in this repository normally do
    # not contain spaces; quote defensively for inspection/use by ld.
    rsp = "\n".join(shlex.quote(a) for a in final_args) + "\n"
    (out / "link.rsp").write_text(rsp)
    print(f"wrote {out / 'manifest.json'}")
    if missing:
        print("note: optional static Tether components absent: " + ", ".join(missing))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
