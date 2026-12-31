# AGENTS.md — Project Guide for AI Agents

## Project Overview

TetherPLC is a soft-PLC that compiles IEC 61131-3 logic — Structured
Text, FBD, and LD — to native code and runs it on a real-time runtime
with a cyclic task engine, a shared-memory process image, a live debug
channel, and hot-swap package management. It is **[HIGHLY
EXPERIMENTAL]**: the acceptance matrix
(`docs/plc/acceptance-matrix.md`) is the honest status source — check
it before claiming a feature works.

Two halves:

- **`compiler/`** — Rust workspace. `tplcc` is the CLI
  (ST/FBD/LD → LLVM IR → `.tplc` package); `tplc-mir` is the middle
  IR; `tplc-st`/`tplc-codegen`/`tplc-rt` are frontend/lowering/
  runtime-contract layers; `tplc-pkg` is the .tplc package library;
  `fbd-model`,
  `fbd-lower`, `plcopen-io` are the graphical-language crates; `tplc`
  is the umbrella binary. Built with **cargo + LLVM 23** (`LLVM_SYS_231_PREFIX`).
  `tplc` also owns **project workspaces**: `tplc new <dir>`
  scaffolds a self-contained project (`.tplc/project.json` manifest,
  `src/`, `.gitignore`, initial git commit via `git2` — no database).
  `run`/`sim`/`dev`/`serve` auto-discover the project by walking up to
  `.tplc/project.json` (`--project` overrides) and compile the
  manifest's `sources` into `build/<project>.tplc`, naming the
  session/image/ctl socket after the project. `tplc git
  status|diff|commit|log|branch` + `tplc projects` expose the
  per-project repo; `tplc serve` mirrors the same ops over `/ws`
  meta (`project_*`, `git_*`, `projects`) for the WebUI Project
  pane. The IDE document round-trips through `manifest.ui`; the
  browser `localStorage` copy is only a fallback when no project is
  open. `tplc serve` **auto-manages a local runtime** unless a target
  was named explicitly (`--ctl`/`TPLC_CTL_SOCK`): a supervisor spawns
  `tether-plc` from the latest build when the ctl backend is down —
  the program always boots RUNNING (the supervisor never passes
  `--stopped`). The browser's `deployed` meta-op freezes the
  explicitly activated package for crash recovery; restarts then
  prefer that artifact (with its DEPLOY_MAP/I/O bindings) over a
  newer undeployed automatic build.
  Exponential backoff, 30 s hung-kill. `--auto-rt`/`--no-auto-rt` and
  `TPLC_NO_AUTO_RT=1` override; `tplc dev` keeps its own lifecycle.
  The supervisor spawns the runtime **directly** (no bridge): when
  the boot package carries a DEPLOY_MAP section (0x31), the runtime
  pumps image↔`<simdir>` transports with in-process threads, and
  serve owns the image lifecycle. Deploy-map drift after a
  successful `PROG_START` restarts the child (hash-compared, so
  logic-only redeploys don't bounce).
- **`runtime/` + `include/tplc/` + `tests/`** — C/C++20. `tether-plc`
  is the realtime runtime executable; `tether-plc-sim` is the
  deterministic step replay used by tests; `tether-plc-bridge` joins
  the process image to file/IO transports; `tplc-ec-pump` is the
  EtherCAT master pump; `tplc-io*` are the Tether IO server/client
  tools; `tplc-image` is the process-image tool. The control channel
  is driven by `tplc` (Rust, `compiler/tplc/`): `tplc ctl` is the
  client CLI, `tplc serve` the `/ws` browser backend, `tplc dev` the
  unified dev stack. Host services (alarms, historian, MQTT, …)
  live under `runtime/host/`; the C ABI surface is `include/tplc/*.h`.

**Submodule dependency:** `tplc-io`/`tplc-ec-pump` need the `Tether/`
git submodule at the repo root (`git submodule update --init
--recursive`; CMake auto-detects it, `-DTETHER_DIR=` overrides). The
EtherCAT stack, fleet catalog (`tether/ethercat/BeckhoffFleet.hpp`),
and `tether_io` protocol all come from there. Tether's own build
tree (`Tether/build`) provides the shared libs `tplc-ec-pump` links
and the `build/bin/*` servers the e2e scripts drive. **Tether is
library-only for new code — never add executables to it**; PLC-facing
tools belong here.

## Build Commands

> **Parallelism:** always `-j8` max (`cmake --build build -j8`,
> `cargo build -j8`). Higher parallelism OOM-kills this machine.

```bash
# Compiler (Rust) — release for real use, debug is fine for tests
cargo build --release -p tplcc -p tplc-pkg -j8   # from repo root
# or the debug binaries tests default to:
cargo build -p tplcc -j8

# Runtime (C/C++) — configure once
cmake -B build
cmake --build build -j8

# Optional features (auto-detected, force with -D)
cmake -B build -DTPLC_ENABLE_MQTT=ON      # libpaho MQTT (FetchContent fallback)
cmake -B build -DTPLC_ENABLE_OPCUA=ON     # open62541
cmake -B build -DTPLC_ENABLE_IEC61850=ON  # libiec61850

# Rebuild just the pump/bridge/etc.
cmake --build build --target tplc-ec-pump -j8
cmake --build build --target tether-plc tether-plc-sim -j8
```

Key outputs in `build/`: `tether-plc`, `tether-plc-sim`,
`tether-plc-bridge`, `tplc-image`, `tplc-io`, `tplc-io-probe`,
`tplc-io-cli`, `tplc-ec-pump`, plus a `tplc-ctl` shim that forwards
to the Rust `tplc ctl` for legacy test invocations.
Compiler binaries: `compiler/target/{release,debug}/tplcc` and `tplc`.

## Test Commands

Tests are ctest-registered (`ctest -N` is the registry of truth) plus
standalone shell e2e scripts. **Exit 77 = SKIP** — tests needing
optional tooling (tplcc, python3, a bus) skip rather than fail.

```bash
cd build && ctest --output-on-failure -j8          # whole suite
ctest -R '<regex>' --output-on-failure             # subset

# Standalone e2e scripts (bash, self-contained, use mktemp dirs):
bash tests/compat/mqtt_journal_io.sh               # example
bash tests/ec/fleet_e2e.sh                         # EtherCAT stack
bash tests/homeassistant/ha_bridge_io.sh
TPLCC=compiler/target/debug/tplcc bash tests/...   # override compiler
```

E2e script conventions: `TPLCC`/`BUILD`/port env vars are
overridable; they `cd` to repo root; they exit 77 when prerequisites
are missing; pass/fail counters print `== N pass, M fail`.

**Stale-binary footgun:** rebuild test targets before trusting
failures — `cmake --build build --target <t> -j8` first.

## Running a Program (verified quickstart)

```bash
TPLCC=compiler/target/debug/tplcc   # or target/release

# 1. compile ST → package (oven.st is the README quickstart example;
#    examples/ha_demo.st needs --lib libraries first — see README)
$TPLCC build oven.st -o /tmp/q.tplc

# 2. create the process image — the name MUST be a POSIX shm name
#    (/name), NOT a filesystem path, and sized for AT vars
./build/tplc-image create /tplc_q 64 64

# 3a. deterministic replay (tests) — --steps takes a STEP FILE:
#     step <n>  time=<ns>  in <i>=<hex>  expect <o>=<hex>
./build/tether-plc-sim --image /tplc_q --package /tmp/q.tplc \
    --steps steps.txt

# 3b. realtime (runs forever)
./build/tether-plc --image /tplc_q --package /tmp/q.tplc \
    --ctl /tmp/tplc_q.ctl

# 4. inspect/control
./compiler/target/debug/tplc ctl /tmp/tplc_q.ctl status
./compiler/target/debug/tplc serve --ctl /tmp/tplc_q.ctl --port 8080   # browser IDE backend
```

## Architecture Essentials

- **Monolithic runtime (migration in progress):** the production
  target is one statically linked executable per program —
  `tplcc build --monolith` links the generated program against a
  prebuilt, cached runtime-core (`build/runtime-core/`, regenerated
  by `tools/make_runtime_core.py` — rerun it after ANY runtime C++
  or Tether change or the monolith silently links stale objects).
  No runtime C++ is ever recompiled per project; trivial monoliths
  build in ~0.26 s here, cache hits ~27 ms. **The monolithic
  architecture is universal, not a monolith-only special case**:
  in every mode netd/mqttd/modbusd/sockd/uaad are engine THREADS
  inside the runtime (the framed control protocol is unchanged —
  shims can't tell); `tplc-mmsd`/IEC 61850 deliberately stays an
  external helper. Hot-swap and shadow work identically in
  monoliths — the executable is dynamically linked, so swap
  generations are ordinary dlopened modules regardless of how
  generation 0 was loaded (proof:
  `tests/monolith/hotswap_inprocess.sh`). Cyclic EtherCAT (raw AND
  udp) is pumped by in-process threads the PLC owns; key= file
  transports are pumped in-process whenever the boot package
  carries a DEPLOY_MAP — serve spawns the runtime directly, there
  is no bridge process in the serve topology (the bridge binary
  remains for manual/legacy use and passes `--no-map-pump` to its
  plc child as the ownership handshake). serve owns the image
  lifecycle (create at spawn, unlink at shutdown). Process
  replacement — freeze/resume + `tplc update` rollback — is the
  mechanism for RUNTIME upgrades only; logic updates are
  zero-interruption in-process swaps. Positive-proof tests live in
  `tests/monolith/` and `tests/ec/serve_inprocess_e2e.sh`.
  Remaining items are tracked in the acceptance matrix.
- **Package format:** `.tplc` = compiled program + task bindings +
  service contracts. `tplcc build` (program) and
  `tplcc build --library --name X lib.st` (reusable FB/FN library —
  carries IrBitcode+TargetObj+StSources). Consumers `--lib` a
  package or point `--libdir` at a directory of `.st`/`.tplc` and
  get autoresolution: undeclared `FB_*`/`F_*` refs pull what they
  use (fixpoint, transitive). Host-target kind=library packages
  link their relocatable TargetObj directly into the native .so
  (needed-provider closure; duplicate baked-in POUs localized),
  while IrBitcode is still linked into the retained package
  bitcode and unreferenced POUs are globaldce'd there. Sources
  still merge for sema/layout either way; foreign-target,
  missing-object, or sourceless packages fall back to the
  bitcode/plain-source inclusion path.
- **Source fidelity (design goal):** every program `.tplc` built from
  a project carries a `SourceManifest` section (0x0040, payload
  `tplc.sources.v1`) with the project manifest metadata plus the
  *complete* authoring document when one exists — `manifest.ui` (FBD
  project JSON, ST sources, HMI screens, curves, tunes, alarms, watch
  expressions, deploy-map override). Plain-source projects carry the
  metadata and `StSources`; UI projects additionally carry `ui`.
  `StSources` stays the compile-input bundle; `SourceManifest` is
  provenance, so a package can always be
  compared against what generated it (diff, audit, re-open in the
  IDE, regenerate a screen from the deployed artifact). Producers:
  `tplc run/dev/serve` and a project-aware `tplc build` pass
  `--source-bundle`; `tplcc build` accepts it directly. The package
  cache keys the bundle bytes, so a screens-only change invalidates
  the artifact. Never strip it from a normal build; libraries may
  carry their own source manifest but program packages are the
  contract. When adding a new source-level document to `PlcProject`,
  extend `SourceManifest` in the same change.
- **Process image:** POSIX shm, `%I`/`%Q`/`%M`/`%MW` areas. `tplc-image
  create <shm-name> <in-bytes> <out-bytes>`; the shm *name* (not a
  path) is the handle — `tplc-image create /tmp/x` fails with -106.
- **Deploy map:** binds image locations to transports — `key=` for
  file/sim channels, `pdo=` for live EtherCAT endpoints. `tplcc build`
  generates a simplified DEPLOY_MAP from FBD device blocks (pdo size
  and image extents are resolved at runtime from Tether bus topology);
  the WebUI can save an explicit override, and `runtime/bridge`
  consumes/validates the result. Legacy explicit v1 maps remain valid.
- **ctl channel:** role-based ops over a socket (`--ctl`). New ops
  get a `TPLC_OP_*` code in the op table; observer-role ops must not
  mutate program state. ABI structs in `include/tplc/` are
  versioned — append fields, never reorder (see `tplc_mqtt.h` ABI v2
  for the pattern: `reserved[]` slots, sizeof-stable additions).
- **Services:** host services (MQTT, historian, alarms, eventlog,
  fieldbuses) are reached through the runtime service vtable; ST
  blocks marshal member layouts into Cfg structs — offsets are
  pinned by layout tests, keep ST member order == C struct order.

## Repo Layout

```
compiler/           Rust crate sources (workspace root is the repo
                    toplevel Cargo.toml; artifacts stay in
                    compiler/target via .cargo/config.toml)
include/tplc/       C ABI headers — one per service/domain
libraries/          ST library sources (built with --library):
                    tempctrl, mqtt, homeassistant, canopen, iolink,
                    profinet, …
compat/             IEC 61131-3 / vendor compat ST wrappers (tc2/tc3)
runtime/
  image/            tplc_image — shm process image
  host/             runtime services + CtlServer
  tether-plc/       realtime executable (main.cpp)
  tether-plc-sim/   deterministic replay
  tether-plc-bridge/, bridge/   process image ↔ transports, deploy-map
  ecpump/           tplc-ec-pump — EtherCAT master pump executable
  tplc-io/          tether_io server/client/cli
tests/              ctest suite + standalone *_io.sh e2e scripts
docs/plc/           as-built specs (architecture.md is the doc map)
examples/           demo .st programs (ha_demo.st etc.)
tools/              tplc-image source, ctl_client.h, oracle adapters
schema/ packaging/ scripts/   package schema, deb packaging, misc
```

## Conventions

- **C ABI discipline:** `include/tplc/*.h` structs are append-only.
  Reuse `reserved[]` padding before growing `sizeof`; bump the ABI
  version constant when semantics change. ST-side layouts in
  `compiler/tplc-mir` must mirror them exactly — there are offset
  tests; run them after touching a header.
- **ST library blocks:** every feature ships as pin-driven FUNCTION_BLOCKs
  so FBD can wire them — no member-array config that FBD can't reach.
  Inputs that should pulse get edge guards inside the FB (see
  `FB_MqttTx`/`FB_HaEntity` — persistent BOOL inputs re-fire every
  scan otherwise).
- **Compat wrappers** (`compat/tc2`, `compat/tc3`) are thin ST
  aliases over the native blocks — keep them that way.
- **E2e tests** live next to their domain (`tests/<area>/`), are
  bash + the Python fake broker/devices under `tests/compat/`, and
  must skip (77) cleanly without prerequisites.
- **Docs:** `docs/plc/architecture.md` §7 is the doc map — new
  subsystems get a spec page there. README is the user-facing
  quickstart; keep commands verified against real binaries.
- Commits: short imperative subject; body explains *why*. Sign-off
  trailer as usual.

## String memory format (widened 2025-12)

STRING and WSTRING share one memory shape: `[1+cap x i16]` — element 0
is the length **in the element type** (u16le at the member offset),
chars/units zero-extended into i16 slots at member+2 stride 2.  Before
the widening, narrow strings were `[1+cap x i8]` with a one-byte length
that wrapped at 256 (a 300-char literal read back LEN 44) — the MQTT
discovery JSON truncation in real HA was the motivating failure.

Consequences that matter when touching anything string-adjacent:

- the inline string ops in codegen (LEN/CONCAT/LEFT/RIGHT/MID/FIND/
  INSERT/DELETE/REPLACE, comparisons, str_fit) are element-type-generic
  — they key off the array element type and needed no changes.  Do not
  add narrow-specific logic to them; fix the type construction instead.
- rt marshalling converts exactly once at the service boundary:
  `rslen`/`sunits_to_bytes`/`bytes_to_sunits` in tplc-rt/src/lib.rs.
  Never pass raw FB string memory to a service — it is i16 units, not
  packed bytes.  mqtt.rs is the reference implementation.
- FB member offsets are COMPUTED in tplc-mir layout; the rt mirrors
  them as hand-written constants.  `tools/rt_offsets.py verify 2`
  checks all ~730 of them against `tplc-mir/examples/dump_layouts`;
  `write 2` regenerates in place.  Run verify after touching any
  builtin layout.  (the `2` is the length-prefix width.)
- migration state: mqtt.rs fully migrated; the other protocol files
  have correct regenerated constants but byte-format marshalling
  still — migrate per the mqtt.rs pattern before trusting their
  suites.  FB_Mqtt PAYLOAD/RXPAYLOAD/WILLPAYLOAD are cap 511 (was
  255) because discovery JSON does not fit in 255.

## Gotchas (learned the hard way)

- **In-process engines (netd/mqttd/…):** all libcurl traffic —
  HTTP(S), websocket (incl. wss), SMTP(S), FTP — runs on engine
  threads inside the runtime in every mode since the monolithic
  unification; the framed control ABI is unchanged. Historical
  context: this traffic once ran in `tplc-netd`/`tplc-mqttd` helper
  processes so seccomp could deny network sockets in the scan
  process — in-process engines make that containment unclaimable
  (re-signed-off in `docs/plc/monolith-security.md`). The
  standalone helper binaries still build but nothing spawns them.
- **Tether IO over UDS:** `TPLC_MOTION_IO`/`TPLC_EC_IO`/… accept
  `unix:<path>`; `tether_io_motion_server` and `tether_io_ec_server`
  take `--uds PATH`, and `tplc-io --uds PATH` serves the WebUI bridge
  over AF_UNIX. The sandboxed runtime must never use the TCP forms.
  The scan process reaches them through framed AF_UNIX control
  sockets; in-process shim objects implement the service vtables.
  There is exactly ONE netd control fd, owned by a single
  `HttpService` object that exposes all four vtables — never create
  independent objects reading the same fd (they steal each other's
  frames).
- **vtable cookie mechanics in that object:** consumers pass the
  vtable member address as the callback cookie. `svc_` MUST stay the
  first data member — the http `self()` is a raw static_cast and any
  member declared before `svc_` silently misadjusts every http
  callback (heap corruption that oddly leaves ws/smtp/ftp suites
  green, because their self functions correct by `offsetof`). New
  vtables need their own offsetof-corrected self — see `wsSelf`.
- **compressed sim time vs out-of-process networking:** scan-stepped
  replay compresses the wall clock, but netd/mqttd round trips need
  real milliseconds — the legacy in-process services pumped curl
  synchronously inside scans and never depended on wall-clock. Scan
  tests exercising networking need `--hold-ms 1` (see tc3_http,
  tc3_ftp, ha_docker_e2e). One-bit-short divergences (ff0e vs ff0f)
  are the artifact signature; `step 0: plc died` is NOT — that's a
  crash, investigate the binary.
- **never trust a passing migration test without proving traffic
  takes the new path** — a silent fallback to the legacy in-process
  service keeps suites green. Verify positively (e.g. `tplc-netd`
  visible as a child process).
- **pgrep/pkill -f self-match:** a pattern that appears in your own
  shell command line kills/matches the shell itself. Anchor patterns
  (`^python3 tests/...`) or kill by PID.
- **leaked monoliths distort timing tests machine-wide:** monolithic
  `.tplx` runtimes are scan-paced (`hz:0` is intentional) and pin a
  core at 100% CPU forever. A leaked one from an interrupted test
  inflates loadavg for hours and silently flakes every
  timing-sensitive suite (scan-lateness checks above all). Before
  trusting a latency/timing failure, check
  `ps aux | grep -E '\.tplx|tether-plc'` for leftovers and kill by
  PID; on a desktop under real use, expect multi-ms CFS wakeup noise
  regardless — timing gates must be load-aware (see
  tests/debug/stress.sh for the pattern).
- libcurl behaviors that cost days: `CURLOPT_CONNECT_ONLY` wants `1L`
  (2L runs the full protocol); `curl_easy_cleanup` closes the socket
  even after connect-only completes, and the multi interface
  terminates connect-only transfers on handle removal — the working
  ws pattern is worker-thread blocking perform + adopt the live easy
  handle + `curl_easy_send/recv` (see netd); libcurl ignores
  `SSL_CERT_FILE` itself (the CLI implements it) — netd wires CA env
  handling explicitly; curl suppresses nothing automatically —
  `Expect: 100-continue` costs 1s per streamed upload if not disabled.
- FTP URL semantics in curl: LIST needs a trailing slash or curl
  RETRs the path as a file; build URLs by stripping the base trailing
  slash and appending the escaped path (double slashes break CWD
  semantics).


- `tether-plc-sim --steps` takes a **file**, not a count; format is
  `step <n>  time=<ns>  in <i>=<hex>  expect <o>=<hex>`.
- Sim replay runs **faster than wall-clock** — one-shot timed injects
  race the run; use periodic/repeated injects or long step counts.
- `tplc-image create` wants a POSIX shm name (`/tplc_x`), not a path.
- Never `pkill -f <pattern>` where the pattern appears in your own
  command line — it kills the shell. Kill by PID.
- Level-held BOOL outputs re-trigger edge logic every scan — guard
  with previous-state members inside the FB.
- An FB does nothing until `Execute := TRUE` — a common silent-test
  bug.
- MQTT: `TRANSPORT` 0–4 = auto/tcp/ssl/ws/wss; service journal
  (ABI v2 ops `MQTT_STATUS`/`MQTT_JOURNAL`) only records messages the
  program actually polls. WebUI Events pane consumes them.
- HA onboarding shares `compiler/tplc/src/ha.rs` between `tplc ha
  discover/add` and the `ha_discover` meta-op. Export (PLC→HA) creates
  entities via MQTT discovery; import (HA→PLC) is channel kind 7 and
  reads HA's `mqtt_statestream` topic (`homeassistant/<domain>/<obj>/state`).
  Runtime transports: `--link mqtt` (FB_HaEntity/FB_HaBridge), `api`
  (FB_HaApiEntity over the FB_HaApi builtin: REST read/command/write +
  /api/websocket event subscription, http:// only), `auto` (FB_HaSync,
  MQTT first + REST fallback). Never re-publish an existing entity's id
  over MQTT — import is read-only there. FB_HaBridge registers a default
  last-will (`tether/<Dev>/avail` = OFF, retained) when WillTopic is
  empty — without it a dead PLC leaves avail=ON retained and HA shows a
  live-looking entity whose commands vanish. FB_HaSync (auto/api link)
  forwards AutoWr to its MQTT entity; omit it and HA commands are
  received but never latch — the entity exists yet can't be toggled.
- HA validates unit/device_class pairs on MQTT discovery (temperature
  needs `°C`/`°F`/`K`, NOT `degC`); the python fakes don't. Discovery
  JSON now rides the widened STRING ABI (the bridge assembly buffer is
  STRING[511] and the MQTT channel payload is STRING[511]); truncating
  mid-structure still produces invalid JSON that HA drops silently.
  `tests/homeassistant/ha_docker_e2e.sh` (real HA + mosquitto in
  docker, automated onboarding via /api/onboarding + REST config flow
  for the mqtt integration) is the honest end-to-end gate.
- rustc 1.99+ drags `DW.ref.rust_eh_personality` + core statics into
  every staticlib (even panic=abort leaf code) — tplcc links packages
  with `-Wl,--gc-sections` and strips the personality artifact
  post-link; without that the runtime hidden-state scan rejects every
  rt-linked package.
- EtherCAT live discovery (BRD over UDP) **does not work in this
  sandbox** — `tests/ec/fleet_e2e.sh` and `tplc-ec-pump --scan` fail
  with "no slaves discovered" even on unmodified code. Unit-test the
  catalog/parser layer; treat live-bus results as environment-gated.
- `tplc-ec-pump` writes `.fleet`/`.topology`/`.bus` artifacts into
  `--simdir` — both on `--scan` and on pump bring-up. `.topology` is
  v2 JSON (key/coupler_idx/channel counts/SII name/supported) and
  feeds the WebUI Discovery bus tree via `GET /bus`; `.bus` validates
  `pdo=` endpoints.
- `tplc-ec-pump` links Tether's shared libraries from `Tether/build`.
  Rebuilding the pump alone is not enough when Tether sources changed:
  an old `libtether_ethercat_master_shared.so` ignores
  `--scan-timeout` and raw scans against a dead link can run ~80 s.
  Rebuild the Tether target (`cmake --build Tether/build --target
  tether_ethercat_master_shared -j8`) as well; `tplc serve` also kills
  a scan after its hard deadline so a stale library cannot hang the UI.
- Multi-bus: each bus is its own pump on `<simdir>/<bus>/` — endpoints
  qualify as `pdo=<bus>/<endpoint>` (files `<simdir>/<bus>/<ep>.tx|.rx`),
  the root bus stays unqualified. `tplc serve` manages pumps via
  `bus_save/start/stop/list/delete` meta-ops (config in
  `<simdir>/buses.json`); the bridge merges catalogs in
  `load_bus_catalog`. `tests/ec/multi_bus_e2e.sh` (bridge level) and
  `serve_multi_bus_e2e.sh` (serve level) run it over UDP slave chains.
- The cmake `tplc-ec-pump` target only exists when configure-time
  prerequisites hold (`TETHER_DIR` + Tether build tree present). A
  cache with `TETHER_DIR=` empty silently drops it — `gmake` then
  reports "nothing to be done" or "no rule" while a stale binary keeps
  running old code. Reconfigure with `-DTETHER_DIR=<path>` before
  trusting pump behavior.
- In-process EtherCAT master (spec: `docs/plc/ec-inprocess-master.md`):
  `tether-plc --ec <iface> --ec-map <deploymap> --ec-bus <name>` runs the
  scan-aligned pump thread (`runtime/ecmaster/` — the ONLY Tether-facing
  TUs; target is C++23 for Tether's bit_cast). One single-LRW-frame
  exchange per PLC iteration, whole-block seqlock `%Q`/`%I` copies.
  Hardware-verified on EK1100 + EL2004. Gotchas learned the hard way:
  `tplc_image_read_outputs/write_inputs` are master-role ops gated on
  `is_creator` — the pump thread copies the public handle and flips the
  flag (no bridge exists in-process; without this the wire carries zeros
  while everything reports success). `TplcImageHeader` is 256 bytes, not
  64 — `%Q` byte 0 lives at `hdr->out_off` (typically 0x200), read the
  offsets from the header, never assume. `LogicalBusMaster` is in Tether's
  device_drivers library (`src/Beckhoff/`) because it builds on
  TerminalBase — putting it in ethercat_master creates a circular link.
- Linux termios `B*` values are inputs to `cfsetispeed`/`cfsetospeed`,
  not portable `c_cflag` bits — glibc's sane-`speed_t` ABI makes them
  literal baud values. Never OR them into `c_cflag`; serial services must
  use the `cfset*speed()` API or later opens can fail before writing.
- WebUI (`TetherWebUI/` submodule) mirrors the terminal catalog in
  `src/plc/deploymap.ts` — keep `pdo=` endpoint names in lockstep
  with `fleetInfosFromText` keys (`el1014.c1`, `.c1.2`, …), and real
  channel counts in lockstep with Tether's `fleetModuleCatalog`
  (`di`/`dout` channels, bytes derived).

## Docs Map

- `README.md` — build, quickstart, feature tour (verified commands)
- `docs/plc/architecture.md` — concepts + doc map (§7)
- `docs/plc/testing.md` — test taxonomy and gates
- `docs/plc/plc-runtime.md`, `process-image.md`, `io-mapping.md` —
  runtime internals
- `docs/plc/deploymap`-adjacent specs: `io-mapping.md`,
  `tether-io-attach.md`
- `docs/plc/ec`/`profinet.md`/`canopen.md`/`iolink.md` — fieldbuses
- `docs/plc/acceptance-matrix.md` — honest feature status
- `USERSTORIES.md`, `MISSING.md` — roadmap and known gaps
