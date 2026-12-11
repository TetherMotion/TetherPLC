//! `tplc bus` — fieldbus health at a glance.
//!
//! The debugging pain this answers: the PLC image, the bridge and the
//! HMI can all look perfectly healthy while the wire is dead — outputs
//! frozen in whatever state the slave last latched. Every layer above
//! the pump rewrites its own files happily; nothing anywhere said
//! "the pump died 40 minutes ago".  This command reads the pump's
//! artifacts directly and tells the truth about each layer:
//!
//!   pump process  — is anything even driving the bus?
//!   .state        — the pump's once-per-second heartbeat (cycles/
//!                   errors/link). Fresh = frames flow. Stale = the
//!                   outputs you see are NOT reaching hardware.
//!   .topology     — what is physically attached (scan artifact)
//!   endpoints     — .rx/.tx freshness per slave terminal
//!
//! Exit code is meaningful for scripts: 0 = all configured buses live,
//! 1 = at least one bus dead/stale/unpumped.

use serde_json::Value;
use std::path::{Path, PathBuf};

struct BusHealth {
    name: String,
    dir: PathBuf,
    topology: Option<Value>,
    state: Option<Value>,
    state_age_ms: Option<u64>,
    endpoints: Vec<(String, String, u64, String)>, // key, dir, file age ms, hex content
    pump_pids: Vec<u32>,
}

fn now_ms() -> u64 {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0)
}

fn file_age_ms(p: &Path) -> Option<u64> {
    let m = std::fs::metadata(p).ok()?.modified().ok()?;
    let ms = m
        .duration_since(std::time::UNIX_EPOCH)
        .ok()
        .map(|d| d.as_millis() as u64)?;
    Some(now_ms().saturating_sub(ms))
}

fn read_json(p: &Path) -> Option<Value> {
    serde_json::from_str(&std::fs::read_to_string(p).ok()?).ok()
}

/// pump processes whose cmdline references this simdir — scoped by
/// absolute path so two buses never cross-match.
fn pump_procs(dir: &Path) -> Vec<u32> {
    let mut out = Vec::new();
    let needle = dir.to_string_lossy().into_owned();
    if let Ok(rd) = std::fs::read_dir("/proc") {
        for e in rd.flatten() {
            let name = e.file_name();
            let Some(s) = name.to_str() else { continue };
            let Ok(pid) = s.parse::<u32>() else { continue };
            let Ok(cmd) = std::fs::read_to_string(format!("/proc/{}/cmdline", pid)) else {
                continue;
            };
            if cmd.contains("tplc-ec-pump") && cmd.contains(&needle) {
                out.push(pid);
            }
        }
    }
    out
}

fn scan_bus(dir: &Path) -> Option<BusHealth> {
    let topo = read_json(&dir.join(".topology"));
    let state = read_json(&dir.join(".state"));
    let has_any = topo.is_some()
        || state.is_some()
        || dir.join(".fleet").exists()
        || dir.join(".bus").exists();
    if !has_any {
        return None;
    }
    let state_age_ms = state
        .as_ref()
        .and_then(|_| file_age_ms(&dir.join(".state")));
    let mut endpoints = Vec::new();
    /* endpoint freshness — for rx files the consumer is the pump; a
    rx file rewritten constantly proves the BRIDGE is alive, which
    is exactly the layer confusion this command exists to untangle,
    so report ages per direction with correct attribution */
    if let Ok(rd) = std::fs::read_dir(dir) {
        for e in rd.flatten().take(256) {
            let fname = e.file_name().to_string_lossy().into_owned();
            for suffix in [".rx", ".tx"] {
                if let Some(key) = fname.strip_suffix(suffix) {
                    if key.starts_with('.') || key.is_empty() {
                        continue;
                    }
                    let age = file_age_ms(&e.path()).unwrap_or(u64::MAX);
                    let hex = std::fs::read(&e.path())
                        .map(|b| {
                            b.iter()
                                .take(64)
                                .map(|x| format!("{:02x}", x))
                                .collect::<Vec<_>>()
                                .join(" ")
                        })
                        .unwrap_or_default();
                    endpoints.push((
                        key.to_string(),
                        suffix.trim_start_matches('.').to_string(),
                        age,
                        hex,
                    ));
                }
            }
        }
    }
    endpoints.sort();
    endpoints.dedup();
    Some(BusHealth {
        name: dir.file_name()?.to_string_lossy().into_owned(),
        dir: dir.to_path_buf(),
        topology: topo,
        state,
        state_age_ms,
        endpoints,
        pump_pids: pump_procs(dir),
    })
}

fn fmt_age(ms: u64) -> String {
    if ms == u64::MAX {
        return "never".into();
    }
    if ms < 1_500 {
        return "live".into();
    }
    if ms < 60_000 {
        return format!("{}s ago", ms / 1000);
    }
    format!("{}m ago", ms / 60_000)
}

fn al_state_name(code: u64) -> &'static str {
    /* AL_STATUS low nibble — INIT/PREOP/SAFEOP/OP per ETG.1000 */
    match code & 0x0F {
        0x01 => "INIT",
        0x02 => "PRE-OP",
        0x04 => "SAFE-OP",
        0x08 => "OP",
        _ => "?",
    }
}

fn report_bus(h: &BusHealth) -> bool {
    println!("bus {}", h.name);
    println!("  dir {}", h.dir.display());

    /* layer 1: pump process */
    if h.pump_pids.is_empty() {
        println!("  pump      ✗ NO PUMP PROCESS — the wire is dead regardless of what anything above shows");
    } else {
        println!(
            "  pump      pid {}",
            h.pump_pids
                .iter()
                .map(|p| p.to_string())
                .collect::<Vec<_>>()
                .join(",")
        );
    }

    /* layer 2: heartbeat — the authoritative wire-health signal */
    let mut live = false;
    match (&h.state, h.state_age_ms) {
        (Some(st), Some(age)) if age < 3_000 => {
            let cyc = st.get("cycles").and_then(|v| v.as_u64()).unwrap_or(0);
            let err = st.get("errors").and_then(|v| v.as_u64()).unwrap_or(0);
            let hz = st.get("hz").and_then(|v| v.as_u64()).unwrap_or(0);
            println!(
                "  wire      ✓ LIVE — {} cycles, {} exchange errors, {} Hz (heartbeat {})",
                cyc,
                err,
                hz,
                fmt_age(age)
            );
            live = err == 0 || cyc > err * 100;
        }
        (Some(st), Some(age)) => {
            let cyc = st.get("cycles").and_then(|v| v.as_u64()).unwrap_or(0);
            println!(
                "  wire      ✗ DEAD — heartbeat {} ({} cycles frozen) — outputs in the image are NOT reaching hardware",
                fmt_age(age),
                cyc
            );
        }
        _ => {
            println!("  wire      ✗ no heartbeat — pump never ran with state reporting (or artifacts wiped)");
        }
    }

    /* layer 3: topology — what's physically there */
    if let Some(t) = &h.topology {
        if let Some(slaves) = t.get("slaves").and_then(|v| v.as_array()) {
            println!("  topology  {} slave(s):", slaves.len());
            for s in slaves {
                let idx = s.get("i").and_then(|v| v.as_u64()).unwrap_or(0);
                let key = s.get("key").and_then(|v| v.as_str()).unwrap_or("?");
                let part = s.get("part").and_then(|v| v.as_str()).unwrap_or("?");
                let name = s.get("name").and_then(|v| v.as_str()).unwrap_or("");
                let rx = s.get("rx").and_then(|v| v.as_u64()).unwrap_or(0);
                let tx = s.get("tx").and_then(|v| v.as_u64()).unwrap_or(0);
                let io = match (tx > 0, rx > 0) {
                    (true, true) => format!("in {}B out {}B", tx, rx),
                    (true, false) => format!("in {}B", tx),
                    (false, true) => format!("out {}B", rx),
                    _ => "no process data".into(),
                };
                println!("    [{}] {} ({}) — {} · {}", idx, key, part, name, io);
            }
        }
    } else {
        println!("  topology  not scanned — run a scan (tplc serve Discovery pane, or tplc-ec-pump --scan)");
    }

    /* layer 4: endpoint freshness with correct per-direction attribution */
    if !h.endpoints.is_empty() {
        println!("  endpoints (file exchange):");
        for (key, dir, age, hex) in &h.endpoints {
            /* the byte content IS the wire value for outputs — showing
            it next to the producer attribution makes "image says ON,
            wire carries 00" visible in one line */
            if dir == "rx" {
                println!(
                    "    {}.rx = [{}]  written {} — producer: bridge (%Q image)",
                    key,
                    hex,
                    fmt_age(*age)
                );
            } else {
                println!(
                    "    {}.tx = [{}]  written {} — producer: pump (slave inputs)",
                    key,
                    hex,
                    fmt_age(*age)
                );
            }
        }
    }
    println!();
    live
}

/// `tplc bus [status]` — zero-arg health scan of every bus artifact
/// dir under the project's simdir.
pub fn cmd_bus(args: &[String]) -> i32 {
    let sub = args.first().map(|s| s.as_str()).unwrap_or("status");
    if sub != "status" {
        eprintln!("usage: tplc bus [status]  — fieldbus wire health from pump artifacts");
        return 2;
    }
    /* same simdir resolution as serve: project walk-up, else the
    /tmp fallback — the artifacts are the interface, no ctl needed */
    let cwd = std::env::current_dir().unwrap_or_else(|_| PathBuf::from("."));
    let simdir = crate::project::discover(&cwd)
        .map(|root| root.join(".tplc").join("sim"))
        .unwrap_or_else(|| std::env::temp_dir().join("tplc-sim"));
    if !simdir.is_dir() {
        eprintln!(
            "no simdir at {} — no bus has ever run here (start one via tplc serve or tplc-ec-pump)",
            simdir.display()
        );
        return 1;
    }
    let mut buses: Vec<BusHealth> = Vec::new();
    if let Ok(rd) = std::fs::read_dir(&simdir) {
        for e in rd.flatten() {
            let p = e.path();
            if !p.is_dir() || e.file_name().to_string_lossy().starts_with('.') {
                continue;
            }
            if let Some(h) = scan_bus(&p) {
                buses.push(h);
            }
        }
    }
    buses.sort_by(|a, b| a.name.cmp(&b.name));
    if buses.is_empty() {
        eprintln!(
            "no bus artifacts under {} — nothing scanned or pumped yet",
            simdir.display()
        );
        return 1;
    }
    let mut all_live = true;
    for h in &buses {
        if !report_bus(h) {
            all_live = false;
        }
    }
    if all_live {
        0
    } else {
        1
    }
}
