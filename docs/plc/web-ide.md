# Web IDE — TetherWebUI's `TetherPLC` Board

The browser-side engineering surface: project model, ST editor, FBD
canvas, task/watch/deploy consoles, live monitoring/force, compile
diagnostics, and event push. Implemented as a separate `TetherPLC`
board in `TetherWebUI` (`src/plc/`) so existing Machine/Motion/Analyze/
Service boards are untouched.

## 1. Architecture

```
PlcIde (Lit element, src/plc/plc-ide.ts)
 ├── store.ts      project (fbd.v1 doc + stSources + tasks) in localStorage
 ├── model.ts      TS mirror of compiler/fbd-model (fbd.v1 schema)
 ├── st-editor.ts  CodeMirror 6 + StreamLanguage ST mode + lint diags
 ├── fbd-canvas.ts SVG canvas: blocks, wires, marquee, undo, validation
 ├── sigs.ts       block pin signatures (mirror of fbd-lower::resolve)
 ├── types.ts      FBD type system: parse, coerce, infer, typecheck
 ├── palette.ts    full block catalog + live pin-value keys
 ├── stiface.ts    ST interface parser (library FB decls → pins)
 ├── curve.ts      temperature-profile model + FBD/ST codegen
 ├── tempcurve.ts  <temp-curve> graphical profile editor
 ├── tune.ts       autotune model + ST handoff codegen
 ├── temp-tune.ts  <temp-tune> graphical autotune editor
 ├── plcopen.ts    PLCopen XML import/export (DOM port of plcopen-io)
 ├── build.ts      compile/pkgmap meta-op client, diag mapping
 ├── mon.ts        catalog naming contract + scalar force encoder
 ├── ctl.ts        PlcCtl — ctl wire protocol over /ws
├── ws.ts         PlcWs — /ws socket: binary ctl frames + JSON meta-ops
 └── hub.ts        DataHub — binds catalog keys, polls bound values
```

One `<plc-ide>` element hosts a pane switcher (explorer / ST / FBD /
curves / tasks / watch / deploy) over a shared `PlcProject`. Everything
compiles through `tplc serve`'s `/ws` meta-ops (`toolchain.md` §3) —
there is no compile or runtime logic in the browser beyond model
validation.

## 2. Project model

The editor's save format is the canonical `fbd.v1` JSON (stable key
order) — the same schema `fbd-model` consumes, so a project round-trips
WebUI ↔ `tplcc` losslessly. `PlcProject` = `{fbd: Project, stSources:
Record<pouName,string>, curves?: Record<pouName, CurveProfile>,
tunes?: Record<pouName, TuneCfg>}` (the `curves`/`tunes` maps hold the
Curves-pane editor models per POU). PLCopen XML is exchange-only
(import/export, never the save format). ST sources are stored per-POU
name; FBD POUs live in `fbd.pous[].networks[]`.

## 3. ST editing

`st-editor.ts` wraps CM6 (`@codemirror/{state,view,language,commands}`):
line numbers, gutter folding, bracket matching, indent-on-input,
history, drawSelection, tab-indent. `st-lang.ts` is a `StreamLanguage`
tokenizer aligned with the ruSTy lexer set — POU decls, control flow,
elementary types, `16#`/`T#`/`2#` literals, `(* *)`+`//` comments. It's
a tokenizer, not a grammar: highlighting only, no grammar-driven
autocomplete (the design reserves that for a richer `tplccd`).

Diagnostics arrive via `@codemirror/lint`: `diagsForFile` filters the
last check's `CompileDiag`s to the visible file, `byteToOffset` maps
`tplcc`'s UTF-8 byte spans onto CM6's UTF-16 code-unit positions (they
diverge on non-ASCII), and the IDE applies them in `updated()` so
positions survive edits. Problem-strip clicks jump the caret to the
exact span via `st-editor.jumpTo`.

## 4. FBD canvas

SVG, one `<fbd-canvas>` per shown network. State: `Set<blockId>`
multi-select + optional `selWire`, `pending` (wire being dragged),
`marquee`, `vb` (viewBox pan/zoom), undo/redo snapshot stack.

- **Block palette** — grouped and searchable (`find block…`): bit logic,
  arithmetic, comparison, selection, shifts, conversions (`X_TO_Y` for
  every scalar pair), timers, edge/bistable, counters, **Devices**,
  **Project** POUs, **Libraries** (every `FUNCTION_BLOCK` found in an
  attached ST source) and one group per installed library file
  (tempctrl / TC2 / TC3 compat packs, `.tplc` packages). The
  operator/builtin set mirrors exactly what `fbd-lower` accepts
  (`op_kind` + `builtin_sig`), so any palette entry compiles. Library
  pins come from `stiface.ts` (attached sources) or `catalog.ts`
  (`blocks` meta-op on `tplc serve` — `tplcc blocks --json` over every
  `--libdir`); placing a catalog block fires `need-libsrc`, the IDE
  fetches the `libsrc` meta-op and stores the source in `stSources` for
  navigation, documentation, and fallback portability. Unmodified
  auto-attached copies are marked in `PlcProject.autoLibs` and omitted
  from compile inputs: the serve backend autoresolves the library from
  its `--libdir`s, preferring a compatible binary `.tplc` package when
  one is installed. Editing the copy drops the marker, so a customized
  library source is compiled inline again.
- **Block documentation** — every palette item and canvas block opens a
  styled HTML tooltip on hover/focus with the block kind, a prose
  description, and its input/output interface (direction, IEC type, init,
  and source pin comments). Built-in operators/FBs carry hand-written
  documentation; library and project blocks use the comment block attached
  to the ST declaration (nearest block naming the POU, else the file
  header) and trailing `//` comments in VAR sections. `tplcc blocks --json`
  exposes the same `description` fields. The library search matches
  descriptions as well as names, types, and hints.
- **Device blocks (`kind: 'device'`)** — fieldbus terminals such as
  Beckhoff EK modules. The palette's Devices group offers templates
  (EK1108 8×DI, EK1123 8×DO, EK1122 2×AI+2×AO, EK1110 4×DI+4×DO) plus a
  wizard (terminal name, DI/DO/AI/AO, channel count, type, base byte)
  that generates channel pins; mixed templates emit both channel
  groups into one block. The properties panel's channel table edits
  every pin's name / direction (`var_output` = device→logic,
  `var_input` = logic→device, `var_in_out` = both) / type / `AT`
  process-image address. Each channel compiles to a located variable —
  inputs alias `%I`/`%Q`/`%M` reads, outputs generate assignments into
  them — so DI→logic→DO wiring is real image traffic, and pins show
  live values via `plc.image.<I|Q|M>.ch.<pou>.__dev<id>_<pin>`. A device
  may wire its own pins (AI→AO on one terminal) without tripping the
  cycle check.
- **Pin parameters** — the properties panel renders a typed row per
  input pin (wired pins show `wired`): BOOL → checkbox, everything else
  → a literal input pre-filled from `params`; edits write
  `params[<pin>]` (the lowerer's literal fallback), so unconnected FB/
  device/ST inputs are configurable without leaving the canvas. TIME
  inputs accept forgiving duration spellings (`3s`, `500ms`, `1h30m`,
  `PT3S`, or canonical `T#3s`/`TIME#200ms`); the field shows that syntax
  in its placeholder/tooltip and malformed durations are marked inline.
- **Typechecking (client-side, live)** — `types.ts` mirrors
  `tplc-mir::ty`: `parseTy` (scalars, `ARRAY[lo..hi] OF T`, `STRING(n)`,
  user POUs), `compatible`/`convertible`/`narrows`/`unifyNum`, operator
  result typing and builtin FB pin types. `inferNetwork` seeds pin types
  from declarations, propagates them through wires and operators to a
  fixpoint, and reports: type mismatch = **error** (same matrix the
  compiler uses — e.g. `BOOL → REAL` is rejected, `LREAL → REAL` is a
  narrowing **warning**), operator class violations (BOOL-only,
  numeric-only, int-only operands). Unwired TIME inputs additionally
  validate their literal params against the same duration parser the
  compiler uses, so `3ss` is an immediate pinpointed error while `3s`
  and `1h 30m` are valid. Offending wires render red/amber, pins get a
  coloured ring, the status strip counts errors vs warnings, and every
  pin exposes `<title>name : TYPE</title>`.
- **Live sync** — when the ctl connection is bound, every block pin
  shows its polled value. Variable blocks read `plc.<pou>.<var>`;
  FB/function pins read `plc.<pou>.<instance>.<member>`. `DBG_FIELDS`
  only exports top-level program fields, so `tplc-io` decodes the
  package TYPC table and recursively expands STRUCT/FUNCTION_BLOCK
  members into those dotted catalog entries (see
  `tether-io-attach.md`); the browser reaches them through the
  `tplc serve`'s `/tether-io` WebSocket→SLIP bridge. Operator outputs are
  scan temporaries (not exported) and stay blank. The IDE binds
  **all** `plc.*` params/signals, so member keys are polled alongside
  program vars.
- **Editing** — port-snap wire drop (out→in, one source may fan out),
  shift-click pin negation, group drag (one undo step), marquee select,
  clipboard with `nextNodeId` remap (no id collisions), align,
  multi-delete, `Ctrl-A`, `P` on a selected wire (or the ⌁ toolbar
  button) toggles its live probe — the lowerer emits a `__probe_<id>`
  field whose value renders beside the wire.
- **Validation (client-side mirror of `fbd-lower/resolve.rs`)** —
  unconnected required inputs, double-driven pins, missing blocks,
  algebraic cycles (FB feedback is legal, matching the lowerer). Runs
  on every change; invalid networks still save (the model is the truth)
  but the canvas flags them. Required means operator inputs, builtin FB
  pins (TON/TOF/TP/T_RETRIG/T_BLINK/T_WATCHDOG/T_ACCUM, triggers,
  counters, SR/RS) and inline-ST pins; a
  user/library FB input left open is legal — the lowerer keeps its blob
  value — so `FB_AtcProfile`/`FB_AtcPid` don't drown the strip in
  warnings for optional pins.
- **Live overlays** — variable blocks show their polled value under the
  `%at` label; `probe` wires show `plc.<pou>.__probe_<id>` beside the
  source pin; blocks flagged by `fbd{sheet,node}` diags get a red
  outline (the graphical counterpart of ST squiggles).
- **Inline `ST` blocks** — palette `ST` adds a `kind: 'st'` block with
  `pins: IfaceVar[]` and `params.CODE`. The properties panel edits the
  pin table (name / in · out · in_out · var / type / initializer) and
  the ST body in a multiline editor; the block's signature (and thus its
  pins on the canvas) is derived from `pins`, with `var_in_out` visible
  on both sides. `tplcc` expands the block into a generated
  `FUNCTION_BLOCK`, so FBD keeps 100% interop with ST in both
  directions: FBD calls any ST POU, ST calls any FBD POU.

## 4b. Temperature curve editor

`<temp-curve>` (pane **Curves**) is a graphical programmer for the
`Atc_TempCtrl` library's `FB_AtcProfile`:

- A segment table (`dwell`/`ramp °/s`/`ramp time`/`step`/`loop`/`end`)
  with target °C, timing, guaranteed-soak band, event word, plus
  `PvStart`, `CycleTime`, and an optional controller
  (`FB_AtcPid`/`CascadePid`/`Smith`/`Lqr`/`Lqg`/`RelayTune`, seeded with
  limits so it runs before tuning).
- An SP-vs-time preview; dragging a point retunes its target and
  duration.
- The profile is **persisted per POU** (`PlcProject.curves`), so pane
  switches and reloads keep the table. With no saved state the editor
  **recovers the profile from the POU's own blocks** (`profileFromPou`:
  instance/controller from the FB blocks, the SEG table parsed back out
  of the inline `st` body, wiring names from the var blocks), so an
  imported `.fbd.json` opens with its real curve instead of defaults.
- **run/pv/hold/reset/out** fields auto-wire the generated blocks to
  interface vars (creating them if missing: `BOOL` for run/hold/reset,
  `LREAL` otherwise) — RUN → `prof.RUN` + controller enable, PV →
  `prof.PV` + controller PV, HOLD/RESET → the profile, `prof.SP` →
  controller setpoint, controller output → out var. Wiring is
  idempotent: an already-driven pin keeps its source.
- **Re-inserting updates in place** — same config block, same instance,
  same wires; only the SEG table, cycle time and controller type change.
  Appending a second profile would be an `INST_REUSE` error.
- **Insert into POU** emits real blocks, not a mockup: an inline `st`
  config block whose body writes `PROF.SEG[i].*` / `NUM_SEG` /
  `PvStart` / `CycleTime` one-shot, wired to the `FB_AtcProfile`
  instance through a `var_in_out` pin (aggregate inputs cannot be
  call-bound), plus the controller FB. Execution order is handled by
  the lowerer's dependency sort, so the profile holds its run request
  until the table is loaded.
- **Library dependency**: the pane checks whether any project source
  declares `FB_AtcProfile` + `ST_AtcSeg`; if not, it offers a one-click
  *attach `.st`* (`atc_tempctrl.st`) that stores the source in
  `stSources`. Sources attached automatically from the backend catalog
  are compile-time references, not duplicated user code: while unedited
  they are omitted from the compile file set and resolved by the serve
  backend (binary package when available, source fallback otherwise).
  Editing or manually attaching a source keeps/compiles it inline.
  Attached sources that are not POUs are listed under **Libraries** in
  the explorer with a detach button.
- **Export .st** instead emits a standalone `FUNCTION_BLOCK` source
  (same body, `PROF` as `VAR_IN_OUT`) into `stSources` and registers the
  POU in the tree, so it is editable as ST and callable from both
  languages.

The checked-in `tests/mixed/ui_profile.fbd.json` is this editor's
output for a complete project (profile + PID + RUN/PV/SP/OUT wiring);
`tests/mixed/e2e.sh` builds it and `tplcc`'s `ui_curve_profile_runs`
unit test runs it for 90 s of simulated time, asserting the ramp and
soak.

## 4c. Autotune editor

`<temp-tune>` (same **Curves** pane, below the profile editor) wires up
the `Atc_TempCtrl` tuner family:

- Four methods: **relay feedback** (`FB_AtcRelayTune` → PID Z-N gains),
  **step identification** (`FB_AtcStepIdent` + `FB_AtcTuneRules` → PID
  FOPDT gains), **LQR** (`FB_AtcLqrTune` → `K1/K2/Ki`), and **LQG**
  (`FB_AtcKalmanTune` + `FB_AtcLqrTune` → `L1/L2` + `K1/K2/Ki`).
- Editable tuner params (model matrices `A*/B*/Q*/R`, relay amplitude,
  step-test windows, DARE iteration caps…) seeded with sane defaults.
- Interface-var bindings: `run` → Execute, `pv` → Actual (process-driven
  tuners only — matrix tuners have no Actual pin), `sp`/`out`/`reset`
  where the FB supports them, `apply` → the gain-apply strobe.
- **Live readout**: the handoff mirrors every tuner output to plain
  `plc.<pou>.<inst>_<pin>` catalog vars (BOOL/DINT/INT/LREAL), so the
  pane shows Ku/Tu/cycles, FOPDT K/Tau/Theta, or solver K/L gains live
  without decoding FB instance blobs.
- **Insert into POU** adds the tuner FB blocks plus an inline `st`
  handoff whose `VAR_IN_OUT` pins alias the tuner and controller
  instances. On the APPLY strobe it copies gains into the controller's
  input members (`CTL.Kp := TUNE.Kp`, `CTL.L1 := KAL.L1`, …) — the
  tuned members are stripped from the controller block's params so the
  handoff owns them (a param binding would clobber the gains every
  scan). `tunerFromPou` recovers the config from existing blocks.
- Persisted per POU as `PlcProject.tunes`.

`tests/mixed/ui_tune{,_step,_lqg}.fbd.json` are this editor's output for
all three shapes; `tests/mixed/e2e.sh` builds them against
`atc_tempctrl.st`. Runtime semantics (VAR_IN_OUT FB aliases, member
writes, apply latch) are covered by `tests/tempctrl/cases/t13_handoff.st`
in the vectors suite.

## 4d. Home Assistant instances + signal onboarding

Home Assistant has its own **Configure → Home Assistant** tab (it is no
longer part of **Discovery**). The tab supports multiple named HA
instances: instance names are the top-level tabs, and the selected
instance has **inputs**, **outputs**, and **connection** sub-tabs. The
Devices document still offers in-context insertion into the chosen FBD
network and a **configure** jump to this tab.

- **Instances** — **+ add** creates a named instance. REST URL and MQTT
  broker settings persist per instance in `localStorage`; the active
  instance is restored across reloads. Long-lived access tokens are
  session-scoped per instance and are not written into the project.
  Removing an instance does not alter already-generated FBD blocks —
  generated blocks carry a copy of their connection parameters.
- **Inputs → new input from Home Assistant** — creates an HA-controlled
  entity definition. **switch** is the default dashboard-switch case;
  button/event are momentary HA→PLC inputs. The HMI control kinds are
  **select** (dropdown — needs its comma-separated options),
  **light** (dimmer: brightness 0..100 as one LREAL, 0 = off, plus the
  on/off aspect), **cover** (position 0..100), and **climate**
  (thermostat: target temperature primary, hvac modes defaulting to
  `off,heat,auto`). Inputs wire **read-only**:
  only the actual-state output (`OutBVal`/`OutValue`/`OutTxt` — climate
  `OutValue2` for the target) is
  connected to the variable — nothing in the PLC can write back and
  command the entity accidentally. For the controllable kinds the
  **bidirectional** checkbox opts into a two-way mirror on one variable
  (the control side `BVal`/`Value`/`Txt`/`Value2` is wired too — PLC
  writes to the variable then command the entity). The **add to FBD now** checkbox
  either inserts the binding immediately or stores it in the
  instance-scoped project catalog. Insertion adds just the block — an
  input presents only its state output pin, an output only its
  desired-value input pin (bidirectional signals both); the composite
  kinds additionally surface their aspect pins (light: `Value`+`BVal`,
  climate: `Value2`/`Value`/`Txt` for target/current-temperature/mode)
  — and the pins
  are wired by hand. Catalog rows can later be inserted with **+ FBD**
  or removed without touching already-generated logic. A climate
  binding can carry a secondary current-temperature variable (group
  insertions expose it as a `<sig>_CT` input pin); without one the
  entity works as a setpoint+mode controller.
- **Inputs → existing inputs from Home Assistant** — enter the
  connection settings, press **scan**, filter/select entities, and use
  **+ import** / **import selected**. Import creates channel kind 7,
  which subscribes to Home Assistant's MQTT statestream topic
  (`homeassistant/<domain>/<object>/state`) and parses it into a PLC
  variable. **Prerequisite:** HA must run the `mqtt_statestream`
  integration — add to `configuration.yaml` and restart:

  ```yaml
  mqtt_statestream:
    base_topic: homeassistant
  ```

  Without it nothing is published on those topics and imports stay
  silent (the REST/api link still works — it polls `/api/states`
  instead). Existing entity ids are never re-published over MQTT. One
  entity → `FB_HaEntity`; several → one inline-ST block driving
  `FB_HaBridge` (one MQTT connection, fanning out over `br1..brN`
  beyond 16 channels). On api/auto links the generated blocks can also
  command the entity (`POST /api/services/<domain>/<service>`) and
  receive pushes over `/api/websocket`.
- **Entity adoption (+ export)** — every scanned entity whose domain
  maps to an export kind also gets a **+ export** button next to
  **+ import**. On an `api` link the generated block commands the
  *existing* entity (`POST /api/services/…` on its real entity_id);
  on `mqtt`/`auto` it creates a discovered entity with the same
  object id — a parallel MQTT twin, since HA discovery cannot retarget
  an entity it did not create. Domains without an export mapping
  (camera, weather, …) show import only.
- **Outputs** — the two PLC→HA output shapes are explicit: numeric
  **sensor** and boolean **binary_sensor**. New outputs can be
  cataloged or inserted immediately; existing POU variables can be
  exposed directly (BOOL → binary_sensor, numeric → sensor). Inserted
  catalog signals arrive as bare blocks with their primary pin visible
  (`+ FBD` never pre-connects anything — wire the pin where the signal
  belongs); only the expose-existing-variable flows wire, because the
  variable they connect is the whole point.
- **Connection** — per-instance HA REST URL + token, scan action, and
  the MQTT broker form (device, MQTT URL, user/pass, TLS, insecure,
  cycle, link). The URL accepts `mqtt://`/`tcp://` (plain),
  `mqtts://`/`ssl://` (TLS), `ws://`/`http://` (WebSocket), and
  `wss://`/`https://` (WebSocket + TLS); a path such as
  `https://ha.example/mqtt` is preserved as the WebSocket upgrade path.
  The **link** selector picks the runtime transport: `mqtt` (default,
  FB_HaBridge groups), `api` (REST only — read/command/state write +
  websocket push; entity creation unavailable), or `auto` (FB_HaSync:
  MQTT first, REST fallback within a scan). api/auto bake the
  long-lived token into the generated ST — treat generated artifacts as
  secrets, and note the runtime REST path is plain http:// only.
- **Library attach** — inserting a binding fetches
  `ha_entity.st`/`ha_bridge.st` through the existing `libsrc` flow, so
  the project stays self-contained.
- **CLI** — `tplc ha discover --url … --token …` and `tplc ha add
  --entity …` / `--signal …` generate the same bindings as a
  `FUNCTION_BLOCK` (one binding → `FB_HaEntity`, several →
  `FB_HaBridge`). `tplc ha add --mqtt-url URL` accepts the same MQTT
  URL schemes and decomposes them into host/port/transport (optional
  `user:pass@` userinfo included).

`ha_discover` is a read-only meta-op; it never mutates project or
runtime state.

## 4e. HMI screens (WYSIWYG designer)

**HMI** is a first-class shell activity; the same workspace is also
embedded in **Configure → Screens**. It is the freeform screen editor
(`<hmi-screen-designer>`). It authors `hmi.screen.v1` documents
(absolute widget positions on a fixed design surface) with three
widget families: display (gauge/bar/digital/lamp/text), data
(trend/alarm board/alarm banner) and control (button/toggle/numeric/
selector/navigation).

Editor surface: grouped palette, drag/8-handle resize with grid snap
and edge guides, marquee/shift multi-select, align/distribute,
z-order, copy/paste/duplicate, keyboard nudge, undo/redo, zoom/grid,
and an inspector with a searchable signal picker, live value,
writability badge and stale-binding warning. **Preview** renders the
composited screen and operates control widgets through the audited
`setParameter` path. **From catalog** generates an editable screen
from the live `plc.*` catalog (same rules as Auto (PLC) and the native
`hmi_remote`); **export/import** round-trip the document.

Screens are project data: `PlcProject.screens` + `activeScreen` are
persisted in `manifest.ui` (so they travel with `.tplc/project.json`,
git and the package's `SourceManifest` provenance section). The legacy
`localStorage` copy is migrated on first load and remains an offline
fallback. The `HMI screen` board tile (`tile-hmi-screen`) is the
runtime viewer; the `HMI screen` board template gives a full-surface
operator view. See `hmi.md` for the document contract and native
parity.

## 5. Compile + diagnostics

Edits autosave the project; the same save hook schedules a debounced
automatic **build** (`AutoBuildCtl`, ~700 ms quiet period). The builder
flushes pending ST editor edits, sends `compile` with `build:true`, and
stores the resulting package client-side when it exactly matches the
current source+deploy-map identity. It deliberately does **not** deploy:
replacing a running program resets cyclic state, so deployment remains
an explicit confirmed action. A successful explicit deploy is reported
back through the `deployed` meta-op; the auto-runtime supervisor freezes
that artifact for crash recovery rather than restarting into newer
automatically built but undeployed code. Automatic diagnostics update
the Problems
list and editor lint markers but do not snap the dock open while the
user is typing incomplete code. The toolbar chip shows the latest
automatic `build ✓/✗`; manual `check` remains as an explicit diagnostic
action.

`projectSources` emits **both** surfaces for a mixed project —
`project.fbd.json` plus every non-empty project `<pou>.st` — because
`tplcc` compiles them as one module (see `fbd-model.md` § "Mixed FBD +
ST"). FBD-authored POUs whose body lives in an `stSource` (empty
networks) are dropped from the emitted JSON: they are editor
bookkeeping, and the ST decl is the implementation; a POU with both
networks and an ST body stays in and produces the duplicate-impl diag.
Unmodified auto-attached library sources (`autoLibs`) are also omitted:
`tplc serve` autoresolves their `FB_*`/`F_*` references from `--libdir`
and can consume binary library objects instead of recompiling library
bodies in the browser-supplied source. `tplc serve` writes each file
into a temp dir and invokes `tplcc check` / `tplcc build` on all of
them; builds use the active project's compile cache, or the per-user
compile cache when no project is active. Source-only libdir hits are
lazily packaged there as binary libraries, so editing application logic
does not recompile unchanged library bodies.

The problems strip renders diags severity-colored and clickable: St
diags open that POU's editor; Fbd diags locate the POU whose network at
`sheet` index contains the `node` id and jump the canvas there.
`start`/`restart` reuse the fresh automatic package when its
source+deploy-map key still matches (the debounced auto-build keeps it
current on every save), and deploy it through whichever path is live:
a healthy ctl backend gets the chunked `PlcCtl.deploy` hot swap, while
a missing backend first freezes the package via the `deployed` meta-op
— the only channel that tells `tplc serve`'s auto-rt supervisor what to
boot — and then waits for the spawned runtime to come up running.
`start` skips the redeploy entirely when the artifact is unchanged;
`restart` always redeploys. Manual `.tplc` upload remains alongside.

### SSH remote Linux targets

Configure → Target can designate an SSH-deployed Linux host as the effective
ctl backend. The project stores only non-secret settings (`enabled`,
destination/alias, optional port and local identity-file path, `acceptNew`,
instance name); authentication remains OpenSSH's job. **Connect** installs or
refreshes the rootless remote agent and opens a Unix-socket-forwarded ctl
tunnel, after which the IDE reopens `/ws` and uses the normal ctl implementation
unchanged. The ordinary start/restart flow then performs three separate steps
in order: ensure the configured SSH target, update the remote machine/runtime
only when its runtime-core/compiler/image/artifact fingerprints require it,
and deploy the logic package through the tunnel. Target switches reset the
same-artifact deploy cache. Supervision mode (`systemd-user` with linger state,
or honest `nohup` fallback), remote pid/artifact, compiler/runtime-core
versions, effective ctl endpoint, and the last machine-layer deployment log are
shown on the same card. Disconnecting closes the tunnel but deliberately leaves
the remote PLC running. The machine-layer protocol and exact update semantics
are specified in `remote-deployment.md`.

## 6. Monitor + force

`hub.ts` binds all `plc.*` params + signals; `pollBoundValues` resolves
bound keys over both entry kinds (params were added for PLC — signals
win collisions). The watch pane lists every bound key with its live
value and, when `entryWritable` (flag `0x02`), a force input + set
button → `mon.writeScalar` (alias-resolved schema, scalar-only —
`io-mapping.md` §5). Canvas overlays read the same `values` map.

## 7. Runtime events (/ws binary frames)

Unsolicited `F_EVENT` ctl frames arrive as binary `/ws` messages —
the raw 16-byte-header ctl frame, same as replies. Each `/ws` client
holds its own greeted UDS session with `SET_NOTIFY(0xFFFFFFFF)`.
`PlcCtl.events(cb)` filters to `0x0E00`-range types and decodes
payloads. The IDE opens it once the
ctl channel is healthy and coalesces refreshes (150 ms) so a restarting
fault loop can't storm the poll path:

- `EV_PROG_TRANSITION` (0x0E01) → swap committed → refresh status
- `EV_FAULT` (0x0E02) → flash `plc fault rc=N` → refresh status

## 8. Deploy console

`PlcCtl` speaks the ctl wire protocol (16B header + LE payload) through
`/ws` binary frames: program/rt/retain status parsers, chunked `.tplc` deploy
(SHA-256 + progress), start/stop/rollback, retain flush/clear/dump
(dump downloads the raw region as `.bin`). The deploy pane shows
prog + rt + retain cards plus the event-driven refresh; the ctl URL is
`localStorage`-persisted (`tether.plc.ctlUrl`, default
`http://127.0.0.1:8089`).

`DEPLOY_COMMIT` only *stores* the package under `packages_dir` — it does
not run it. Both deploy paths (`start`/`restart`, `deploy .tplc…`) then
chain `PROG_STOP` (prepare rejects while RUNNING) → `PROG_PREPARE
<uuid>` → `PROG_START`, so a successful deploy leaves the new program
running. When no ctl backend is up at all, the `deployed` meta-op
instead hands the package to serve's auto-rt supervisor, which spawns
`tether-plc` booting the program running directly (no in-process
swap). State-preserving online change stays on the shadow path
(deploy → `SHADOW_LOAD` → compare → `SHADOW_PROMOTE`). The program
card shows the proto-v2+ status fields: program-set `epoch`, package
`version`, `deployed_at` timestamp, last fault rc/cycle, active force
count, retain dirty bytes, and swap/quarantine state.

### Live-runtime E2E

`TetherWebUI/e2e/live-stack.sh` boots a real `tether-plc` (shm image +
pre-deployed `LiveDemo` package + ctl socket) plus `tplc-io` (dynamic
`plc.*` catalog over TCP) behind `tplc serve` on `:8090`
(`--ctl` = the runtime ctl.sock for `/ws` + `/health`;
`--tplc-io` bridges `/tether-io` WebSocket→SLIP so the browser's
`DataHub` reaches live values). `e2e/plc-live.spec.ts` then drives the
real scan loop from the browser: cycle counters advance, `stop`/`start`
freeze/resume them, task suspend/step/resume hit the scheduler,
`restart` ships a project package that ends up RUNNING, the
debug plane resolves/reads/forces live memory, `plc.*` values stream
into the watch pane across catalog rebuilds, and a deployed TON's
member pins (`plc.<prog>.i1.ET`/`Q`) show live values on the FBD
canvas. The stack spawns automatically when `tether-plc`, `tplc-image`,
`tplc-io` and `tplcc` are built; the spec skips otherwise.

## 9. What is deliberately not here

- No compile logic in the browser — the `compile` meta-op is always server-side
  (`tplcc serve` or `tplcc --json`).
- No variable writes outside the catalog force path — there is no
  `dbg.*` plane yet (plan 12 keeps suspend/step/trace).
- LD networks have a rung renderer (`ld-canvas`) with positional
  contact/coil editing plus a `wire` tool for parallel branches;
  the compiler lowers both positional series rungs and wire-topology
  graphs (OR-merged inputs, NC contacts/coils, cycle diagnostics).
  FB/function elements in rungs are not yet executable. No SFC
  editor — deferred per the language decision.
- No automatic deploy — automatic builds keep the artifact and diagnostics
  fresh, but replacing the running program remains explicit because it
  resets cyclic state.
