# In-process EtherCAT master (scan-aligned logical bus master)

As-built spec for the in-process EtherCAT architecture: the fieldbus
master is a thread inside `tether-plc`, not an external pump process.
Hardware-verified on EK1100 + 2×EL2004 (2026-12).

## Why

The legacy chain — scan writes `%Q` → `tether-plc-bridge` copies into
`.rx` files → `tplc-ec-pump` reads files → wire — has three free-running
loops and two filesystem copies in the data path. Structurally:

- frames can carry torn multi-slave state (one slave's byte from scan
  N, another's from scan N+1);
- the pump cadence has no relation to PLC iterations;
- an orphaned/dead pump is invisible — every indicator green while the
  wire is dead (observed in the field: the pump wrote to the wrong
  physical memory for an hour with 0 errors);
- two masters can fight over the same NIC.

The in-process architecture removes all four failure classes.

## Architecture

```
tether-plc
 ├─ scan engine (cyclic tasks)
 └─ EcPumpThread per bus  (runtime/ecmaster/)
      per cycle, scan-aligned:
        1. wake on scanIterationDone() — called once per PLC iteration
        2. one seqlock-bracketed WHOLE-%Q block read
        3. scatter deploy-map pieces into the flat logical output image
        4. ONE whole-bus LRW exchange (single frame, all slaves)
        5. gather logical input image, one seqlock-bracketed WHOLE-%I
           block write
```

- **Once per PLC iteration**: the scan engine calls
  `scanIterationDone()` at the iteration boundary; the pump wakes and
  exchanges. If the scan stalls, the pump free-wheels at ~20 ms so
  slaves hold OP and inputs stay live.
- **Whole memory block synchronized**: host copies are whole-region
  seqlock-bracketed blocks; the wire side is a single LRW frame
  carrying every slave's process data. Torn state is impossible on
  both sides.
- **No orphan pumps**: the master socket lifetime is owned by the
  runtime process. Pump death == PLC death — visible, not silent.
- **No files in the data path**: `.rx`/`.tx` files are not used.

## Tether side — `LogicalBusMaster` (reusable)

`Tether/include/tether/ethercat/LogicalBusMaster.hpp`,
implementation in `Tether/src/Beckhoff/LogicalBusMaster.cpp` (it is
built on `TerminalBase`, so it lives in the device_drivers library —
putting it in ethercat_master creates a circular link dependency).

Responsibilities:

- deep-scan slaves, resolve each slave's SII process layout
  (multi-region, bit-sized terminals included — SM byte length derived
  from PDO bit totals when the SII reports length 0, which real
  Beckhoff digital terminals do);
- map ALL process data into one contiguous logical address space and
  program FMMUs accordingly;
- bring the bus to OP with live PDO traffic (slaves cannot reach OP
  without it);
- expose `outImage()/inImage()` flat byte spans plus an endpoint table
  (`key`, `is_input`, `offset`, `length`, `slave`);
- `exchange()` performs one externally-paced whole-bus LRW exchange
  and tracks `cycles()/errors()`.

### LogicalAddressManager SM2/SM3 fix

`LogicalAddressManager::buildAddressMap()` historically keyed
process-data presence off the legacy SM2/SM3 type fields. Real
Beckhoff terminals carry process data on SM0/SM1 and were silently
dropped from the logical map (`slave N FMMU/SAFE-OP failed`, err 7 =
LogicalMapMissing). Fixed to use the `rxpdo_size`/`txpdo_size` fields
that `finalizeMapping()` computes for arbitrary SM channels.

## TetherPLC side — `runtime/ecmaster/`

Two translation units, deliberately the ONLY place Tether headers are
included — the rest of `tether-plc` sees byte spans and counts, never
Tether types. Compile cost is confined here; the target needs C++23
for Tether's `std::bit_cast` use.

- `ecmaster.hpp/.cpp` — thin adapter owning the `LogicalBusMaster`.
- `ecpump_thread.hpp/.cpp` — the scan-aligned pump thread, deploy-map
  parsing/binding, seqlock block copies, `.state` artifact.

### CLI

```
tether-plc --image /x --package p.tplc --ctl sock \
    --ec eth0 --ec-map deploy.map --ec-bus EtherCAT
```

`--ec-bus` selects the bus name prefix for `pdo=<bus>/<endpoint>`
deploy-map lines (empty = root bus, unqualified endpoints).

### Master role in the image API

`tplc_image_read_outputs`/`write_inputs` are gated on `is_creator` —
in the legacy chain the bridge was the image creator (master role),
the PLC attached in PLC role. With the pump in-process there is no
bridge, so the pump thread copies the public `TplcImage` handle and
asserts `is_creator = 1` on its copy. Same shm, same seqlocks — only
the role guard differs. Without this, every output read fails with
`TPLC_E_IMG_STATE` and the wire carries zeros while the scan commits
correct data (the exact failure observed during bring-up — the blinking
ECAT LED proved exchanges happened, but of zeros).

## Wire-health surfacing — `.state`

The pump thread writes `<simdir>/<bus>/.state` (root bus:
`<simdir>/.state`), derived from the `--ec-map` path's directory —
the same v1 JSON schema the standalone pump writes:

```json
{"v":1,"ts":...,  "cycles":N,"errors":M,"hz":0,
 "inprocess":true,"link":true,
 "endpoints":[{"key":"el2004.c1","dir":"rx","bytes":1}]}
```

Rewritten once per wall-clock second (never cycle-paced — cycle-count
cadence stalls exactly when it matters). `hz:0` marks scan-paced
operation; `inprocess:true` distinguishes in-process buses from legacy
pumped ones. A stale artifact means a dead wire — either the exchanges
froze or the whole PLC process is gone, which in this architecture is
the same event as the pump dying.

## serve/bridge deploy-flow integration (implemented)

`tplc serve` deploys raw-kind buses through the in-process master:

- `spawn_bridge` (`compiler/tplc/src/serve/rt.rs`) reads `buses.json`,
  passes `--ec-buses <simdir>/buses.json` + `--ec-map` into the PLC
  argv and `--skip-pdo <raw bus list>` to the bridge.
- `tether-plc --ec-buses` re-reads the config every ~2 s regardless
  of program state: bus_start/stop/delete propagate without a PLC
  restart; one pump thread per bus. `bus_stop` persists
  `"enabled":false` in `buses.json`; the PLC treats a disabled entry
  like a removed one and stops that pump thread. `bus_start` flips it
  back to true. Interface edits restart only the affected pump. Raw
  buses therefore have no serve child process at all — serve reports
  them as `inprocess:true` and derives `running` from the fresh
  in-process `.state` heartbeat.
- `tether-plc-bridge --skip-pdo` drops pdo channels owned in-process
  from the file-copy path (validation still runs).
- Discovery scans still use the standalone pump directly — only the
  cyclic data path moved in-process.  udp slave-chain emulation keeps
  the external-pump file path (`spawn_bus_pump` short-circuits for
  kind=raw only).

## ctl status surfacing (implemented)

`TPLC_OP_RT_STATUS` is append-only extended with aggregate in-process
EtherCAT counters plus one packed `TplcCtlEcBusStatus` row per pump
thread. Each row carries the bus name, running flag, last exchange
verdict (`link`), endpoint/slave counts, `cycles`/`errors`, and the
last exchange time in the same wall-clock-milliseconds units as the
`.state` artifact. The ctl CLI prints the aggregate and per-bus rows:

```
ethercat   1 bus(es) (1 running)  cycles 207  errors 0
  ec EtherCAT     running  link up   endpoints 1 slaves 3 cycles 207 errors 0 last 6 ms ago
```

The rows describe only in-process pump threads owned by the runtime.
Each pump thread re-asserts the legacy image-master heartbeat after an
exchange attempt returns, and the scan loop aggregates the per-bus
exchange verdicts into `master_status`: `RUN` when active buses are
exchanging, `DEGRADED` when at least one is failing or silent for more
than two seconds. A wedged pump therefore goes heartbeat-stale instead
of being masked by the scan
thread, so the pre-existing `master_st`/`master_hb` fields remain
truthful even though no bridge process exists.

External legacy pumps remain file/artifact-based and are surfaced by
`tplc bus` / serve bus health instead. A configured bus whose bring-up
fails remains visible as a stopped row with `last never` rather than
vanishing (the precise reason stays on runtime stderr/the serve deploy
log). After startup the meaningful liveness signal is the `last ...
ago` exchange timestamp — in this architecture a truly dead pump
thread almost always means the PLC process itself is gone, in which
case ctl is unreachable anyway.
