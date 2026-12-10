//! Compiler-owned DEPLOY_MAP generation.
//!
//! The compiler owns the PLC-side part of the deploy map: which image
//! byte ranges belong to which transport endpoint. It deliberately does
//! NOT duplicate fieldbus topology logic. `pdo=` channels omit their
//! byte size; the runtime resolves that against the live Tether bus
//! topology/catalog (the `.bus` artifact for file-pumped buses, or the
//! in-process master's endpoint bindings). Likewise the image extents
//! are inferred from the resolved channels. This keeps generated maps
//! short and avoids the old parallel mapper/epoch-hash drift failure
//! mode. Hand-written v1 maps with explicit `image`, `size`, `bind`,
//! and `hash` lines remain valid runtime input.

use std::collections::{BTreeMap, HashSet};
use tplc_mir::ir::{At, AtRegion, IoBind};

type AtKey = (u8, u64, u8, char);

fn at_key(at: &At) -> AtKey {
    let region = match at.region {
        AtRegion::I => 0,
        AtRegion::Q => 1,
        AtRegion::M => 2,
    };
    (
        region,
        at.byte,
        at.bit.unwrap_or(u8::MAX),
        at.width.to_ascii_uppercase(),
    )
}

#[derive(Default)]
struct EndpointSide {
    min_pin_byte: u64,
    exact_off: Option<u64>,
    pins: HashSet<AtKey>,
}

fn parse_u64(s: Option<&String>) -> Option<u64> {
    s?.trim().parse().ok()
}

struct DeviceSides {
    endpoints: BTreeMap<(String, bool), EndpointSide>,
    /// Any valid device pin, including virtual/file-transport devices
    /// with no PDO endpoint. Such pins are strong evidence that the
    /// project intends external I/O; bare ST AT vars alone are not.
    saw_device_pin: bool,
}

/// Collect `(endpoint, direction)` process-data sides declared by FBD
/// device blocks. The AT key set lets us distinguish endpoint-owned pins
/// from unrelated located vars that happen to share image space.
fn endpoint_sides(srcs: &[(String, String)]) -> DeviceSides {
    let mut out: BTreeMap<(String, bool), EndpointSide> = BTreeMap::new();
    let mut saw_device_pin = false;
    for (fname, text) in srcs {
        if !fname.ends_with(".fbd.json") {
            continue;
        }
        let Ok(project) = fbd_model::from_json(text) else {
            continue;
        };
        for pou in &project.pous {
            for net in &pou.networks {
                for blk in &net.blocks {
                    if blk.kind != fbd_model::BlockKind::Device {
                        continue;
                    }
                    let endpoint = blk.endpoint.as_ref().filter(|e| !e.trim().is_empty());
                    for pin in &blk.pins {
                        let Some(at_text) = &pin.at else { continue };
                        let Some(at) = fbd_lower::parse_at(at_text) else {
                            continue;
                        };
                        let input = match at.region {
                            AtRegion::I => true,
                            AtRegion::Q => false,
                            AtRegion::M => continue,
                        };
                        saw_device_pin = true;
                        let Some(endpoint) = endpoint else { continue };
                        let side =
                            out.entry((endpoint.clone(), input))
                                .or_insert_with(|| EndpointSide {
                                    min_pin_byte: u64::MAX,
                                    ..EndpointSide::default()
                                });
                        side.min_pin_byte = side.min_pin_byte.min(at.byte);
                        side.pins.insert(at_key(&at));

                        /* SII-described devices carry the exact sync-manager
                        base in params because leading padding/status bytes
                        may not have a representable IEC pin. The byte count
                        itself is intentionally not copied into the map —
                        live Tether topology is authoritative for it. */
                        let prefix = if input { "pdo_in" } else { "pdo_out" };
                        let exact_off = parse_u64(blk.params.get(&format!("{prefix}_off")));
                        let exact_bytes = parse_u64(blk.params.get(&format!("{prefix}_bytes")));
                        if exact_bytes.unwrap_or(0) > 0 {
                            side.exact_off = exact_off.or(side.exact_off);
                        }
                    }
                }
            }
        }
    }
    out.retain(|_, side| !side.pins.is_empty());
    DeviceSides {
        endpoints: out,
        saw_device_pin,
    }
}

fn sanitize_key(s: &str) -> String {
    let mut out = String::new();
    for c in s.chars() {
        if c.is_ascii_alphanumeric() || matches!(c, '_' | '-' | '.') {
            out.push(c);
        } else {
            out.push('_');
        }
    }
    if out.is_empty() {
        "ch".into()
    } else {
        out
    }
}

struct FileRun {
    input: bool,
    off: u64,
    end: u64,
    name: String,
}

/// Group non-device `%I`/`%Q` bindings into contiguous file-transport
/// byte runs. Bit-level bindings share their containing byte, so one
/// channel per binding would overlap; runs are the smallest simple
/// ownership unit that avoids writer conflicts.
fn file_runs(io_bindings: &[IoBind], device_pins: &HashSet<AtKey>) -> Vec<FileRun> {
    let mut rows: Vec<(bool, u64, u64, String)> = io_bindings
        .iter()
        .filter(|b| matches!(b.at.region, AtRegion::I | AtRegion::Q))
        .filter(|b| !device_pins.contains(&at_key(&b.at)))
        .map(|b| {
            let input = b.at.region == AtRegion::I;
            (
                input,
                b.at.byte,
                b.at.byte + b.ty.size().max(1),
                b.name.clone(),
            )
        })
        .collect();
    rows.sort_by(|a, b| {
        a.0.cmp(&b.0)
            .then(a.1.cmp(&b.1))
            .then(a.2.cmp(&b.2))
            .then(a.3.cmp(&b.3))
    });

    let mut runs: Vec<FileRun> = Vec::new();
    for (input, off, end, name) in rows {
        if let Some(last) = runs.last_mut() {
            if last.input == input && off <= last.end {
                last.end = last.end.max(end);
                continue;
            }
        }
        runs.push(FileRun {
            input,
            off,
            end,
            name,
        });
    }
    runs
}

/// Generate the simplified DEPLOY_MAP text for a program. Returns
/// `None` when the program has no `%I`/`%Q` transport bindings (`%M`
/// scratch is not transported).
pub(crate) fn generate(srcs: &[(String, String)], io_bindings: &[IoBind]) -> Option<String> {
    let sides = endpoint_sides(srcs);
    let endpoints = sides.endpoints;
    let device_pins: HashSet<AtKey> = endpoints
        .values()
        .flat_map(|side| side.pins.iter().copied())
        .collect();
    let files = file_runs(io_bindings, &device_pins);
    if !sides.saw_device_pin {
        return None;
    }

    let mut text = String::from(
        "# generated by tplcc — pdo sizes and image extents resolve against live Tether topology\n",
    );
    for ((endpoint, input), side) in &endpoints {
        let off = side.exact_off.unwrap_or(side.min_pin_byte);
        text.push_str(if *input { "in" } else { "out" });
        text.push_str(&format!(" off={off} pdo={endpoint}"));
        if !input {
            text.push_str(" safe=zero");
        }
        text.push('\n');
    }
    for run in &files {
        let key = format!(
            "{}_{}",
            if run.input { "in" } else { "out" },
            sanitize_key(&run.name)
        );
        text.push_str(if run.input { "in" } else { "out" });
        text.push_str(&format!(
            " off={} size={} key={key}",
            run.off,
            run.end - run.off
        ));
        if !run.input {
            text.push_str(" safe=zero");
        }
        text.push('\n');
    }
    Some(text)
}
