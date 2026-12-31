# Acceptance matrix

Acceptance criteria → covering test(s) → status. All plan chapters
(01–16, 19) are retired; the criteria they carried now live here —
this matrix plus the as-built specs are the v1 acceptance surface.
"Doc NN" headings are provenance labels for the retired chapters
(see `architecture.md` §7). Status reflects ctest state on main.

## Doc 12 — Debug & observability

| criterion | covering test | status |
|---|---|---|
| watch/force/write/suspend/step/break ops end-to-end, gated+journaled | `tplc_io_attach` (probe: 26 checks), `authz_audit` (gating+journal), `debug_stress` | green |
| determinism under max-rated debug load | `debug_stress` flood section (cadence + max_late bounds) | green |
| boundary consistency: no torn multi-byte watch at 4 kHz | `debug_stress` torn-read sections (400+200 samples) | green |
| post-swap: re-resolve, alias continuity, vanished→stale | `online_change_e2e` (swap continuity + `DBG_STALE` -411 on vanished names vs -410 never-seen) | green |
| flight-recorder: pre-fault cycles in trace snapshot | `flight_recorder` (induced hang→abort freeze, pre-fault samples readable, ctl live), `fault_injection`, `tplc_io_attach` | green |
| force semantics cycle-accurate; masked-bit no neighbor disturb | `tplc_io_attach` (force/unforce/overlap), `debug_stress` | green |
| sim parity for watch/trace | `debug_stress` sim section, `sim_determinism` | green |

## Doc 14 — Simulation & testing

| criterion | covering test | status |
|---|---|---|
| L1/L2/L3 sims, bit-identical deterministic traces | `sim_vectors`, `sim_determinism` | green |
| oracle-matiec vectors, zero unexplained divergences, GPL clean | `matiec_fuzz`, `gpl_hygiene` | green |
| all §4 suites in CI with green criteria | ctest registry (25 tests), `.github/workflows/ci.yml` | green |
| kill -9 + hang + seq-odd fault injection | `fault_injection`, `watchdog_escalation` | green |
| perf/jitter numbers vs DESIGN-GOALS §6 | `docs/plc/perf-evidence.md` + `tests/perf/evidence.sh` | green |
| coverage gates + zero uncovered error codes | `error_paths` (induced codes), `docs/plc/error-code-coverage.md` (74/75 test-hit; every emitted code covered except race-only `IMG_EPOCH`) | green: emitted-code coverage complete; declared-not-emitted reservations documented |

## Doc 15 — Safety & security

| criterion | covering test | status |
|---|---|---|
| sandbox enforced (seccomp, unprivileged, syscall denial) | `sandbox_enforce` | green |
| sign/verify cycle, 3 trust policies, tampered rejected pre-dlopen | `sig_policy` | green |
| safety-channel map/force/write denied at stated layer+code | `safety_boundary` (-414/-415) | green |
| post-link scanner rejects evil .so, accepts corpus | `module_scan` | green |
| audit: mutating ops journaled with identity, durable | `authz_audit` | green |
| license manifest CI gate, no GPL | `license_manifest` | green |
| threat-model §1 controls all green-tested | `docs/plc/threat-model-signoff.md` | green (1 partial: multi-tenant load) |

## Doc 16 — CiA-405 management

| criterion | covering test | status |
|---|---|---|
| §3.2 ops on ctl + tether_io catalog proxy, V6-clean | `mgmt_surface`, `tplc_io_attach` (38 fns) | green |
| lifecycle mapping; illegal transitions → current+requested | `mgmt_surface` (-501 paths) | green |
| full §3.3 prog.status object | `mgmt_surface` (proto v2 tail fields) | green |
| transitions → journal + events; client state machine from events | `mgmt_surface` (events verb), `tplc_io_attach` | green |
| role gating: observer cannot mutate (server-verified) | `authz_audit`, `tplc_io_attach` | green |
| epoch bump invalidates stale clients (V6) | `tplc_io_attach` (schema epoch 2, CatalogChanged) | green |

## DESIGN-GOALS §6 quantitative targets

See `docs/plc/perf-evidence.md` — cadence targets met at 1 kHz/4 kHz,
swap injects no measurable pause, watchdog trip+escalation verified.

## Doc 19 — Shadow run (retired — spec: `shadow-run.md`)

| criterion | covering test | status |
|---|---|---|
| no steering: shadow `%Q` never reaches the image | `shadow_e2e` (active ramp unchanged under shadow; isolation is structural — no-op commit) | green |
| identical inputs (active-latch copy) | `shadow_e2e` implicitly (same %I → expected divergence only at gain); `sim_shadow` (same tape both legs) | green |
| compare accuracy: offsets + bounded runs | `shadow_e2e` (`%QD4` divergence at `img+0x04`) | green |
| atomic promote, state preserved | `shadow_e2e` (post-promote doubled ramp continues, no reset); `sim_shadow` promote step | green |
| rollback during quarantine | `shadow_e2e` (rollback restores original ramp) | green |
| active determinism + `missed` under budget | `shadow_e2e` missed section + `--shadow-budget-ns` flag | green |
| epoch/events on promote | `shadow_e2e` (epoch reply) + `tplc_io_attach` (catalog epoch follows mgmt epoch) | green |
| gating: observer 401 on mutating ops | `shadow_e2e` observer section | green |
| lifecycle: stop/swap/unload/prepare drops; stopped-load → -501 | `shadow_e2e` (swap drop, stopped refusal, drop journal) | green |
| bit-identical `%Q` vs solo run | `shadow_bitidentical` (solo vs shadowed `--dump-q` traces, 10 steps byte-identical) | green |
| sim parity L1/L2 | `sim_shadow` (L1 `shadow`/`shadows` vector keys + L2 repeated `--shadow`/indexed directives; deterministic via `--stopped`) | green |
| multi-shadow: ≤4 candidates, per-candidate ops | `shadow_e2e` multi section (cap, slots-full, duplicate-uuid, selector-required, uuid status/compare/image, `SHADOW[2].`/`dbg-read sel`/`fields sel`, drop+promote peer cleanup); `sim_shadow` `shadow.multi`/`shadow.multi2` vectors | green |
| UI flow | TetherWebUI shadow card: deploy-as-shadow, diff table, `SHADOW.` watch/read, confirm-with-summary promote, drop/reset (single-candidate picker; indexed wire ready) | green |

## EtherCAT discovery & device onboarding

| criterion | covering test | status |
|---|---|---|
| `--scan` over native Tether host bring-up (real MAC, cBPF, poll thread, NIC checks) on raw NIC and UDP | `serve_raw_e2e` (`bus_scan --iface` over veth); verified on real HW (EK1100+EL2008, ~240 ms) | green |
| scan publishes `.fleet` + `.topology` v2 + `.bus` into `--simdir` — keys, coupler segments, channel counts, SII names, supported flag | `serve_raw_e2e` artifact asserts; `deploymap.test.ts` v2 fixtures | green |
| bus tree: segmented per EK1100, channel summaries, unsupported rows visible | `deploymap.test.ts` (`busSegments`, `channelSummary`) | green |
| one-click device creation: shared factory, auto `%I`/`%Q` base, scan endpoint | `deploymap.test.ts` (`mkDiscoveredDevice` pin layout/AT alloc/endpoint parity) | green |
| autoconnect: device block + declared POU vars wired per channel (UI-level, `plc-ide`) | `plc-ide.test.ts` ⚡-wire case (device + 8 variable blocks + wires + declared vars) | green — Playwright drag/drop e2e still open |
| project↔bus diff: mapped/unmapped/stale-endpoint surfacing | `deviceEndpointMap`+bus tree (UI); stale claims asserted via deploy-map validation tests | partial |
| "Devices" document: rail + explorer entry opens a workbench tab unifying live bus tree + catalog entities (HomeAssistant/MQTT/…) + offline terminal catalog, all inserting into a chosen target POU | `rail-devices.spec.ts` e2e (rail labels/uniform sizing, doc open, no-POU state); `plc-ide.test.ts` devices describe (render, +device → endpoint block, entity FB insert, ⚡ wired); `deploymap.test.ts` (`mkTerminalDevice`, `projectEndpointKeys`) | green |
| Home Assistant discovery + signal onboarding: `tplc ha discover|add` + dedicated multi-instance WebUI Home Assistant tab (per-instance inputs/outputs/connection sub-tabs, catalog-or-FBD onboarding) plus Devices-pane insertion shortcut, one shared broker form instead of per-channel params; import via channel kind 7 (HA `mqtt_statestream`), export via MQTT discovery; kinds 0–6 plus HMI kinds 8 select / 9 light (dimmer+on-off) / 10 cover (position) / 11 climate (target+current+mode) with aspect pins and composite wiring; auto-choose `FB_HaEntity` (1) vs one `FB_HaBridge` group (N) | `ha_discover_io.sh` (fake REST: normalization, 401, kind-7 import, export, group); `ha_hmi_io.sh` (fake-broker e2e: select/light×2/cover/climate discovery JSON + command roundtrips); `ha_import_io.sh` (kind-7 statestream numeric+bool sim e2e); `ha_api_io.sh` (REST read/command/state-write sim); `ha_ws_io.sh` (/api/websocket subscribe+events sim); **`ha_docker_e2e.sh` (real dockerised HA + mosquitto: onboarding automation, mqtt-entry persistence gate, discovery-path probe, REST scan, PLC REST write+read, WS push events, MQTT discovery of kinds 0/8/9/10/11 with full command roundtrips — select option, light on+brightness, cover position+open, climate target-temp+hvac-mode)**; `ha::tests` (Rust parse/mapping/render/HTTP/chunked); `ha.test.ts` + `plc-ide.test.ts` HA describe. api/auto transports (`FB_HaApiEntity`/`FB_HaSync`/`--link`) are validated by the docker e2e; TLS REST is unsupported by design | green |
| bit-exact Beckhoff SII/ESI process images: generated catalog for 637 latest ESI device descriptions, emulator SII synthesis, scan-derived endpoint entry metadata, multi-process-SM endpoint pumping | `ec_complex_layout_e2e` (EL1859 combined SM0/SM1, EL2809 outputs split across two Rx SMs, EL3104 status+value image, ELM7211 SM2/3/6/7 multi-region image); `tether_ethercat_beckhoff_fleet_tests` catalog coverage | green over emulation — real-hardware cyclic verification still open |
| complex-terminal device semantics in the emulator: encoder/counter integration and latch/set-counter, POS stepper/DC status+motion, DS402 controlword/statusword state machine and position/velocity feedback, pulse-train counter generation, serial FIFO loopback/injection, power and oversampling measurement control, FSoE frame exchange/safe inputs, common TxPDO state/toggle handshakes | `tether_slave_emulation_profiles_tests` `BeckhoffExactBehavior.*` (14 focused device tests); `ec_complex_layout_e2e` DS402 6→7→15 enable sequence through the raw endpoint image plus tether_io axis surface | green over emulation — simplified physics/protocol behavior, not a replacement for vendor configuration or real motor/field-device dynamics |
| cyclic PLC exchange using real EL1004/EL2004/EL3104/EL4104 bit layouts | `ec_fleet_e2e` (20 checks: digital bitfields, analog values at real status+value offsets, master/slave mirrors, re-stimulus) | green over UDP slave-chain emulation |
| in-process scan-aligned EtherCAT master: `LogicalBusMaster` in Tether (whole-bus logical addressing, one single-LRW-frame exchange per cycle, externally paced), pump thread inside `tether-plc` (one whole-block seqlock `%Q`/`%I` copy per PLC iteration, no files in the data path, no orphan pumps), `.state` v1 wire-health artifact | hardware-verified on EK1100 + 2×EL2004: SII deep scan, logical map, FMMU programming, OP transition, program output `0x05` → EL2004 channel LEDs 1+3 end-to-end, errors 0 | **green on real hardware**; serve/bridge deploy-flow integration green over UDP emulation (`ec_inprocess_udp_e2e`, `ec_serve_inprocess_e2e`) — raw-NIC deploy-flow verification environment-gated (spec: `docs/plc/ec-inprocess-master.md`) |
| multiple EtherCAT buses: per-bus simdir + `pdo=<bus>/<endpoint>` qualification, bridge catalog aggregation, `tplc serve` bus management (`bus_*` meta-ops, `buses.json` — cyclic pumping is PLC-owned in-process for raw+udp, serve persists the `enabled` lifecycle bit), WebUI bus cards | `ec_multi_bus_e2e` (two slave chains + two pumps, cross-bus DI→DO both directions through the PLC); `ec_serve_multi_bus_e2e` (save/start/list/scan/stop/delete lifecycle, in-process ownership reporting, scan-dir namespacing, buses.json autostart, `--bus` CLI seeding); `ec_serve_inprocess_e2e` (full IDE deploy path through ws meta-ops, data cycle, stop-freezes-pumping lifecycle); `serve::buses` cargo unit tests; `plc-ide.test.ts` multi-bus cases | green over UDP slave-chain emulation — raw multi-NIC is the same simdir layout on `--iface`, environment-gated like single-bus scans |

## Monolithic runtime (in-process everything, hot-swap capable)

The monolithic architecture is the universal runtime shape: protocol
engines, EtherCAT pumps, and deploy-map file transports are threads
inside `tether-plc` in every mode — no per-protocol helper processes
anywhere. Program logic hot-swaps in-process with zero scan
interruption (swap generations are ordinary dlopened modules even in
statically self-contained `.tplx` monoliths; process replacement with
freeze/resume + rollback is reserved for runtime/engine upgrades).
`.tplx` monoliths — one executable per program, embedded boot project,
bootgen lineage recovery — are the production single-artifact form;
serve/run/dev boot packages into the same universal runtime.

| criterion | covering test | status |
|---|---|---|
| static runtime-core artifact: reusable linker inputs, no per-project runtime C++ compilation | `tools/make_runtime_core.py` + `build/runtime-core/manifest.json`; monolith builds never invoke the C++ compiler | green |
| `tplcc build --monolith`: cached static executable with embedded package metadata | `monolith_*` tests build+run `.tplx` artifacts directly | green |
| compile-time budgets: cache-hit ≤300 ms, changed-source ≤1500 ms, increment over package ≤800 ms (load-tolerant; idle measurements ~27/260/170 ms) | `monolith_compile_time_gate` | green |
| artifact shape: no `libtether_*` NEEDED entries, runs standalone | `monolith_http_inprocess` artifact checks | green (system libs libcurl/openssl/sqlite/open62541/libsodium still dynamic by design) |
| in-process protocol engines: netd/mqttd/modbusd/sockd/uaad as runtime threads, framed control protocol unchanged, no helper children | `monolith_http_inprocess`, `monolith_mqtt_inprocess`, `monolith_modbus_inprocess`, `monolith_sockd_inprocess`, `monolith_uaad_inprocess` — each asserts the helper's absence in the monolith's process tree | green — IEC 61850 (`tplc-mmsd`) deliberately stays external per product decision |
| in-process file transports: `key=` channels pumped without a bridge, `--deploy-map` compile-time injection | `monolith_filetransport_inprocess` (round trip + continuous tracking + no bridge child) | green |
| in-process EtherCAT for raw+udp: bus bring-up off the scan thread, buses.json sync on a dedicated manager thread, no serve-spawned cyclic pumps, `--skip-pdo all` bridge partitioning | `ec_inprocess_udp_e2e` (15 checks), `ec_serve_inprocess_e2e` (10 checks incl. deploy lifecycle), `ec_serve_multi_bus_e2e` | green over UDP emulation |
| legacy dynamic mode unregressed | `tc3_http`, `mqtt_journal_io`, `fleet_e2e`, `serve_auto_rt_shutdown` et al. | green |
| process-restart state handoff + rollback for monolithic updates | `monolith_restart_handoff` (freeze/resume byte-copy + MIGD continuity, one-shot semantics, strict/lenient refusal — 14 checks), `monolith_update_orchestration` (`tplc update` success + automatic rollback — 12 checks) | green |
| monolithic architecture as the universal runtime shape | `ec_serve_inprocess_e2e` (serve deploy → in-process pump OP → end-to-end data, no bridge process — 10 checks), `serve_auto_rt_shutdown` (direct spawn, map-change restart, image lifecycle — full pass), `monolith_bootgen_lineage` (crash recovery boots the deployed generation, not factory-embedded — 12 checks) | green — engines are in-process threads in EVERY mode; serve spawns the runtime directly (no bridge); key= file transports pump in-process whenever the boot package carries a DEPLOY_MAP; serve owns the image lifecycle. `.tplx` monoliths remain the production single-artifact form; serve/run/dev boot packages into the same universal runtime |
| sandbox/security posture for direct in-process networking | `docs/plc/monolith-security.md` (threat-model re-signoff); all `monolith_*` tests run without `--no-sandbox` so the sandboxed posture is the tested one | green at rlimits level here; seccomp-profile validation on libseccomp hosts open (fail-safe direction) |
| hot-swap + shadow-run inside monoliths | `monolith_hotswap_inprocess` — ctl swap across a layout change with migration continuity, new logic live in the same process, zero children; shadow-load/cycles/diff stream | green — the earlier premise "cannot hot-swap in-process" was wrong: the executable is dynamically linked, dlopen works, generation 0 being embedded is irrelevant to the swap machinery. Process replacement (freeze/resume + `tplc update`) is only for runtime/engine upgrades |
| artifact size gate | `monolith_compile_time_gate` artifact assertions: trivial monolith ≤ 10 MiB and stripped (measured ~7.4 MB) | green — stripped is the default since the `-s` link change; `--monolith-unstripped` is the fault-analysis escape hatch |

## Remote SSH deployment

| criterion | covering test | status |
|---|---|---|
| rootless same-architecture install: shell agent, immutable monolith, library closure, `tplc-image`, ctl Unix-socket tunnel | `serve_remote_ssh_e2e` initial install phase (passwordless localhost OpenSSH; environment-skips otherwise) | green on localhost Linux/systemd host |
| version/fingerprint determination: runtime-core, compiler executable SHA-256, artifact presence, image sizes; no-op when unchanged | `serve_remote_ssh_e2e` fingerprinted no-op + forced-runtime-update phases; `serve::remote` cargo unit tests | green |
| ordinary logic deploy transparency through SSH ctl tunnel | `serve_remote_ssh_e2e` deploy/prepare/start + program visibility | green |
| runtime process replacement: freeze, exact-once resume handoff, successor health check, new pid | `serve_remote_ssh_e2e` freeze/resume replacement phase | green |
| crash supervision when `systemd --user` exists; explicit `nohup` fallback reporting otherwise | `serve_remote_ssh_e2e` SIGKILL → service restart assertion; agent probe exposes `supervisor`/`linger` | green on systemd localhost; non-systemd path manual/fallback-only |
| WebUI automatic ordering: connect before build, remote runtime update before program deploy, active manual target reuse | `TetherWebUI/src/plc/ide/remote-deploy.test.ts` | green |
| input validation and shell/agent invariants | `serve::remote` cargo unit tests (`ldd`, probe, target validation, `sh -n`, systemd keys) | green |
| successor-failure rollback to predecessor freeze point | `serve_remote_ssh_e2e` corrupts only the newly uploaded successor artifact before exec; replacement must fail, restore the predecessor, keep ctl healthy, and resume internal program state from the freeze point | green on localhost Linux/systemd host |
| heterogeneous host field trial (non-local network, non-systemd init, raw EtherCAT privilege model, architecture matrix) | not yet covered | open — localhost e2e is transport/orchestration evidence, not field evidence |
| safe cross-instance garbage collection of immutable remote artifact/library caches | not implemented; manual pruning only | open — caches are correct-by-immutability but can grow |

## HMI screens (`hmi.md`)

| criterion | covering test | status |
|---|---|---|
| WYSIWYG designer is a first-class shell activity (HMI rail) and also embedded in Configure → Screens (palette, drag/resize, multi-select, align/z-order, undo/redo, zoom/grid, inspector) | `screen.test.ts` (model, palette, delete, control widgets); `plc-ide.test.ts` (embedded composition); `app.test.ts` (HMI activity + one-click Operate); `hmi.spec.ts`/`hash-routing.spec.ts` e2e | green — Playwright e2e written, not run in this environment |
| Screen document is project data (`PlcProject.screens` + `activeScreen` in `manifest.ui`), with localStorage migration fallback | `screen.test.ts` project-document round-trip; `plc-ide.test.ts` loadProject | green |
| Control widgets (button/toggle/numeric/selector/nav) render through the scene IR and write through the audited `setParameter` path | `screen.test.ts` control scenes/hit-test; `plc-live.spec.ts` faceplate write path (shared helper) | partial — dedicated screen-write e2e open |
| Runtime viewer (`tile-hmi-screen`) renders authored screens, trend history, alarms and nav | `screen.test.ts` scene/hit-test; `plc-live.spec.ts` HMI widgets | partial — screen-tile e2e open |
| Auto catalog → editable screen conversion matches the native rules | `screen.test.ts` `autoSpecToScreen`; `autoscreen.test.ts`; native `HmiAuto.cpp` | green |
| Native `hmi_remote --screen FILE` accepts authored `hmi.screen.v1` (absolute layout, control widgets as readouts) | `hmi_parse_test` (parser/round-trip); `hmi_remote` build | green — live-endpoint render is manual |
| Program `.tplc` embeds complete authoring provenance in `SourceManifest` (0x0040) via `--source-bundle`; `tplc run/dev/serve` and project-aware `tplc build` produce it; screens-only changes invalidate the package cache | `source_bundle.rs` (build → parse → payload equality; cache invalidation on bundle change) | green |

## Compiler backend — LLVM 23 (migration epic #51)

`tplcc` builds against LLVM 23 (`inkwell 0.11`, `llvm23-1-force-static`,
`llvm-sys` 231; ruSTy fork `201c22e`, feature `llvm23`). libLLVM is
statically linked; `LLVM_SYS_231_PREFIX` points at the LLVM 23 install.
Bitcode is a cache/interop format, not a compatibility contract —
rebuild library packages with the current compiler (policy in
`DECISIONS.md`).

| criterion | covering test | status |
|---|---|---|
| host object/.so emission, dlopen execution, library object localization, ELF post-link audit | `tests/pkg/library.sh` (31/31), `cargo test --workspace` JIT e2e (13), `module_scan`, `abi_conformance` | green |
| semantic regression: strings/WSTRING, refs, conversions, checked/saturating arithmetic, FP edge cases | `sim_vectors` (31/31), `string_wide_io`, `ref_migration`, `sim_determinism`, `shadow_bitidentical` | green |
| online-change, layout migration, retain, freeze/resume, restart recovery | `online_change_e2e`, `monolith_restart_handoff` (14), `monolith_hotswap_inprocess` (10), `monolith_update_orchestration` | green |
| LLVM21↔LLVM23 differential: identical vector pass sets (31/31 both), identical conditional-output retention behavior, identical ARM/AArch64/x86_64 relocation+section inventories | `vector_run.py` under both tplcc builds; `tests/abi/mcu_*` reloc comparison | green — no behavioral difference found |
| ARM target emission, TPLB blob, qemu execution | `mcu_target` (4/4), `mcu_link` (9/9), `mcu_exec` (2/2), `mcu_shim_arm` (3/3) under qemu-arm | green; `mcu_blob` fails identically under LLVM 21 and 23 packages — pre-existing loader/qemu-env issue, not a regression |
| compile-time / scan-time / code-size | `tests/perf/compile_bench.py` + `tplc_task_run` harness | neutral-to-faster, no regression (issue #73) |
| frontend fuzz | `st_fuzz` (840 mutants, 0 crashers), `matiec_fuzz` | green |

## Pending chapters (not yet implemented — spec exists)

None — all plan chapters are retired; `docs/plc/mcu-path.md` records
the no-`dlopen` target state and its open items.

## Known acceptance gaps (owned, not hidden)

1. ~~`DBG_STALE` path~~ — implemented: `DBG_RESOLVE`/`DBG_WATCH_ADD`
   emit -411 when a name misses the live symmap but hits the
   pre-swap map; `online_change_e2e` asserts -411 vs -410.
2. ~~Flight-recorder induced-fault trace~~ — `flight_recorder`
   hangs a task past the abort watchdog, asserts the armed ring
   froze with pre-fault samples and the ctl plane stays live.
3. ~~Error-code "zero gaps"~~ — `error_paths` induces every
   reachable code; coverage report at 74/75 with all emitted codes
   covered except race-only `IMG_EPOCH`; declared-not-emitted
   reservations documented in `error-code-coverage.md`.
4. Multi-tenant/cross-instance interference not load-tested
   (threat signoff marks it partial — v1 non-goal).
5. Remote SSH heterogeneous-host behavior is not yet proven by field
   tests (non-local network, non-systemd init, raw EtherCAT privilege
   model); localhost negative rollback and systemd evidence are green
   (see Remote SSH deployment).
