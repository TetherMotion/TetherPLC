# HMI screens — authoring, runtime and native parity

> Status: implemented in the WebUI (`TetherWebUI/src/hmi/`), the
> runtime viewer (`tile-hmi-screen`) and the native client
> (`Tether/examples/hmi_remote.cpp`). This page is the as-built
> contract for the screen document, the WYSIWYG designer, project
> persistence and the package provenance section.

## 1. Screen document (`hmi.screen.v1`)

A screen is an absolutely-positioned widget list on a fixed design
surface. It is plain JSON:

```json
{
  "version": "hmi.screen.v1",
  "name": "main",
  "w": 800, "h": 480,
  "widgets": [
    { "id": 1, "kind": "gauge", "x": 16, "y": 16, "w": 160, "h": 110,
      "label": "PV", "signal": "plc.Main.pv", "unit": "°C",
      "min": 0, "max": 200, "warn": 150, "crit": 180, "decimals": 1 },
    { "id": 2, "kind": "button", "x": 200, "y": 16, "w": 104, "h": 44,
      "label": "START", "signal": "plc.Main.start",
      "mode": "momentary", "onValue": 1, "offValue": 0, "role": "operator" }
  ]
}
```

Widget families:

| family | kinds |
|---|---|
| display | `gauge`, `bar`, `digital`, `lamp`, `text`, `alarmboard` |
| data | `trend`, `alarmboard`, `alarmbanner` |
| control | `button`, `toggle`, `numeric`, `selector`, `nav` |

Control fields: `mode` (`momentary`/`toggle`), `onValue`/`offValue`,
`options` (comma-separated selector labels), `target` (nav screen),
`role` (`operator`/`engineer`). Display fields: `signal`, `label`,
`unit`, `min`/`max`, `warn`/`crit`, `decimals`, `windowSec` (trend),
`maxRows` (alarm widgets), `vertical` (bar), `color`.

`normalizeScreen()` is tolerant: unknown kinds are dropped, geometry
is clamped, ids are renumbered when missing. `screenHitTest()` maps a
screen-space point to the topmost widget; `screenScene()` composites
every widget into one scene IR document.

## 2. WYSIWYG designer

HMI is a **first-class shell activity** (the `HMI` rail button). The
same workspace is embedded in **Configure → Screens**, so authoring is
reachable from both the workflow rail and the engineering IDE. It
mounts `<hmi-screen-designer>`:

- palette grouped Display / Data / Control;
- drag, 8-handle resize, 4 px grid snap and edge/center guides;
- multi-select (marquee + shift-click), align/distribute, z-order,
  copy/paste/duplicate, keyboard nudge, delete;
- undo/redo (snapshot stack, Ctrl+Z / Ctrl+Y);
- zoom, grid toggle, edge/center snap guides;
- inspector with a searchable signal picker, live value, writability
  badge, missing-catalog warning, and role/control fields;
- **Preview** mode renders the composited screen and operates control
  widgets; the host writes through the audited `setParameter` path.

Screens are project data: `PlcProject.screens` + `PlcProject.activeScreen`
are persisted in `manifest.ui` (`.tplc/project.json`) and therefore in
git. The legacy `localStorage` copy (`tether.hmi.screen.*`) is migrated
on first load and remains an offline fallback.

**From catalog** generates an editable screen from the live `plc.*`
catalog using the same rules as the Auto (PLC) board and the native
`hmi_remote` (`src/hmi/autoscreen.ts` / `HmiAuto.cpp`). **Export**
writes `hmi.screen.v1` JSON for `hmi_remote --screen FILE`; **import**
accepts the same document.

## 3. Runtime viewer

The `HMI screen` board tile (`tile-hmi-screen`) renders the selected
project screen (tile option `screen`, else the project start screen)
with live values, trend history and alarm rows. Clicking a control
widget writes through the same audited `setParameter` path; a `nav`
widget switches screens. The **HMI screen** board template gives a
full-surface operator view; the HMI activity's **Operate** button
creates/activates that board for the current screen. The server
enforces roles; the designer marks widgets whose bound catalog entry
is not writable.

## 4. Native parity

The shared **scene IR** (`rect`/`line`/`path`/`text`) is rendered by
SVG on the web and Vulkan/glyb natively; widget parity is pixel-tested
in `src/hmi/parity.test.ts`. Authored screens are also accepted by the
native client:

```bash
hmi_remote --host 127.0.0.1 --port 43770 --screen main.hmi.json --frames 0
```

`parseScreenJson` detects `version == "hmi.screen.v1"`, reads the
design surface (`w`/`h`) and absolute widget positions (`x`/`y`), and
maps control widgets to their native readout (the native renderer has
no input widgets yet). Auto/catalog screens keep the deterministic
grid layout (`ScreenLayout`).

## 5. Package provenance (`SourceManifest`)

Every program `.tplc` built from a project carries the complete
authoring document in the **SourceManifest** section (`0x0040`,
payload `tplc.sources.v1`):

```json
{
  "schema": "tplc.sources.v1",
  "project": { "version": 1, "name": "oven", "sources": ["src/main.st"], ... },
  "ui": { "fbd": {...}, "stSources": {...}, "screens": [...], "curves": {...} }
}
```

`StSources` remains the compile-input bundle. `SourceManifest` is
provenance: it lets a deployed package be compared against what
generated it, re-opened in the IDE, and audited. Producers:

- `tplc run/dev/serve` write `build/source-bundle.json` from
  `.tplc/project.json` (manifest metadata plus `ui` when present) and
  pass `--source-bundle`;
- a project-aware `tplc build` does the same; `tplcc build
  --source-bundle FILE` accepts it directly;
- the WebUI `/compile` path embeds the project manifest when a project
  is open.

When a new source-level document is added to `PlcProject`, extend the
bundle in the same change (design goal in `AGENTS.md`).

## 6. Tests

- `TetherWebUI/src/hmi/screen.test.ts` — normalize/hit-test/scene,
  control widgets, auto conversion, export/import, project persistence.
- `TetherWebUI/src/hmi/parity.test.ts` — web SVG vs native Vulkan
  pixel parity for the scene widgets.
- `compiler/tplcc/tests/source_bundle.rs` — `--source-bundle` lands in
  the package and round-trips.
- `Tether/examples/hmi_remote.cpp` — authored-screen absolute layout
  and `--list` output (manual; needs a Tether IO endpoint).
