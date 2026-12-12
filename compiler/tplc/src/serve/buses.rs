use super::*;
use std::collections::{HashMap, HashSet};

/* ---------------- managed EtherCAT buses ----------------
 *
 * One PLC project can talk to several EtherCAT segments at once: each
 * named bus is pumped by a thread inside tether-plc itself (raw NICs
 * and udp slave-chain links alike) and map channels qualify endpoints
 * as `pdo=<bus>/<endpoint>` (catalog <simdir>/<bus>/.bus — see bridge
 * load_bus_catalog).
 *
 * Configs persist in <simdir>/buses.json.  start/stop is the `enabled`
 * bit: the PLC re-reads the file every ~2 s and brings buses up/down
 * on its own — there are no serve child processes for cyclic data.
 * The standalone tplc-ec-pump binary remains for discovery scans and
 * legacy/direct use only. */

#[derive(Clone, Debug, serde::Serialize, serde::Deserialize)]
pub(crate) struct BusCfg {
    pub name: String,
    /// "udp" (peer+port slave chain) or "raw" (AF_PACKET NIC).
    #[serde(rename = "kind")]
    pub kind: String,
    #[serde(default)]
    pub peer: String,
    #[serde(default = "default_bus_port")]
    pub port: u16,
    #[serde(default)]
    pub iface: String,
    #[serde(default = "default_bus_hz")]
    pub hz: u32,
    /// Desired cyclic-data state.  All buses are pumped inside the
    /// PLC, so start/stop cannot be represented as a serve child
    /// process — it is persisted here and the PLC honors it on its
    /// buses.json re-read.
    #[serde(default = "default_bus_enabled")]
    pub enabled: bool,
}

fn default_bus_port() -> u16 {
    34980
}
fn default_bus_hz() -> u32 {
    500
}
fn default_bus_enabled() -> bool {
    true
}

/// Per-bus respawn bookkeeping for the supervisor thread: consecutive
/// short lives grow the backoff, a >10 s life resets it.
#[derive(Default)]
struct BusRestart {
    fails: u32,
    next_at: Option<std::time::Instant>,
    spawned_at: Option<std::time::Instant>,
}

/// Shared state for the bus_* meta-ops and GET /bus. Child processes
/// are reaped lazily by bus_list/bus_status and by the supervisor.
#[derive(Default)]
pub(crate) struct BusManager {
    procs: HashMap<String, Child>,
    /// name → exit code of the last finished pump (status reporting).
    exits: HashMap<String, i32>,
    /// buses.json cache — invalidated on save/delete.
    configs: Option<Vec<BusCfg>>,
    /// supervisor respawn state per bus name.
    restart: HashMap<String, BusRestart>,
    /// buses the user explicitly bus_stop'ed in this serve process —
    /// the persistent cross-restart gate is BusCfg::enabled=false.
    stopped: HashSet<String>,
}

/* ---- config persistence ---- */

fn buses_path(cfg: &ServeCfg) -> PathBuf {
    cfg.simdir.join("buses.json")
}

/// Bus names: [A-Za-z0-9_.-], 1-32 chars, no leading '.'. "default"
/// is the root bus — its pump writes <simdir>/ directly and its
/// endpoints stay unqualified (pdo=<endpoint>, no bus prefix).
pub(crate) fn valid_bus_name(name: &str) -> bool {
    !name.is_empty()
        && name.len() <= 32
        && name
            .chars()
            .all(|c| c.is_ascii_alphanumeric() || c == '_' || c == '-' || c == '.')
        && !name.starts_with('.')
}

fn load_bus_configs(cfg: &ServeCfg, mgr: &mut BusManager) -> Vec<BusCfg> {
    if let Some(c) = &mgr.configs {
        return c.clone();
    }
    let mut out = Vec::new();
    if let Ok(text) = std::fs::read_to_string(buses_path(cfg)) {
        if let Ok(v) = serde_json::from_str::<serde_json::Value>(&text) {
            if let Some(arr) = v.get("buses").and_then(|b| b.as_array()) {
                for b in arr.iter().take(64) {
                    if let Ok(c) = serde_json::from_value::<BusCfg>(b.clone()) {
                        if valid_bus_name(&c.name) {
                            out.push(c);
                        }
                    }
                }
            }
        }
    }
    mgr.configs = Some(out.clone());
    out
}

fn save_bus_configs(cfg: &ServeCfg, mgr: &mut BusManager, list: &[BusCfg]) -> Result<(), String> {
    /* simdir may not exist yet on a fresh project — nothing else
    creates it until a scan/pump runs */
    std::fs::create_dir_all(&cfg.simdir).map_err(|e| format!("simdir: {e}"))?;
    let text = serde_json::json!({ "buses": list }).to_string();
    std::fs::write(buses_path(cfg), text).map_err(|e| format!("buses.json: {e}"))?;
    mgr.configs = Some(list.to_vec());
    Ok(())
}

pub(crate) fn bus_dir(cfg: &ServeCfg, name: &str) -> PathBuf {
    /* "default" is the root bus — artifacts live directly in simdir
    and endpoints carry no bus prefix. */
    if name == "default" {
        cfg.simdir.clone()
    } else {
        cfg.simdir.join(name)
    }
}

/* ---- process management ---- */

/// SIGTERM a managed pump (it handles SIGTERM for a clean exit) and
/// drop it from the proc table; the exit code lands in `exits`.
fn stop_bus(mgr: &mut BusManager, name: &str) -> bool {
    if let Some(r) = mgr.restart.get_mut(name) {
        r.spawned_at = None;
    }
    if let Some(mut c) = mgr.procs.remove(name) {
        unsafe {
            libc::kill(c.id() as i32, libc::SIGTERM);
        }
        let _ = c.wait();
        mgr.exits.insert(
            name.to_string(),
            c.try_wait()
                .ok()
                .flatten()
                .and_then(|s| s.code())
                .unwrap_or(-1),
        );
        true
    } else {
        false
    }
}

/// Reap finished pumps so bus_list reports real status.
fn reap(mgr: &mut BusManager) {
    let names: Vec<String> = mgr.procs.keys().cloned().collect();
    for n in names {
        let done = match mgr.procs.get_mut(&n) {
            Some(c) => match c.try_wait() {
                Ok(Some(s)) => Some(s.code().unwrap_or(-1)),
                _ => None,
            },
            None => None,
        };
        if let Some(code) = done {
            mgr.procs.remove(&n);
            mgr.exits.insert(n.clone(), code);
            /* supervisor bookkeeping: a >10 s life resets the crash
            counter, a quick death grows the respawn backoff */
            let life = mgr
                .restart
                .get(&n)
                .and_then(|r| r.spawned_at)
                .map(|t| t.elapsed());
            let r = mgr.restart.entry(n).or_default();
            r.spawned_at = None;
            r.fails = if life.is_some_and(|l| l >= std::time::Duration::from_secs(10)) {
                0
            } else {
                r.fails.saturating_add(1)
            };
            r.next_at = Some(
                std::time::Instant::now()
                    + std::time::Duration::from_secs((1u64 << r.fails.min(5)).min(30)),
            );
        }
    }
}

fn pump_status(mgr: &mut BusManager, name: &str) -> serde_json::Value {
    if let Some(c) = mgr.procs.get(name) {
        return serde_json::json!({
            "running": true,
            "pid": c.id(),
        });
    }
    match mgr.exits.get(name) {
        Some(&code) => serde_json::json!({ "running": false, "exit": code }),
        None => serde_json::json!({ "running": false }),
    }
}

/* ---- pump spawn ---- */

/// Build the pump argv for a configured bus. Fleet resolution:
/// <busdir>/.fleet when a previous scan saved one (deterministic
/// bring-up), else `auto` (discover on the link at startup).
fn bus_pump_args(cfg: &ServeCfg, b: &BusCfg) -> (Vec<String>, bool) {
    let dir = bus_dir(cfg, &b.name);
    let fleet = dir.join(".fleet");
    let mut args: Vec<String> = match b.kind.as_str() {
        "raw" => vec!["--iface".into(), b.iface.clone()],
        _ => vec![
            "--peer".into(),
            b.peer.clone(),
            "--port".into(),
            b.port.to_string(),
        ],
    };
    args.extend([
        "--simdir".into(),
        dir.to_string_lossy().into_owned(),
        "--hz".into(),
        b.hz.max(1).to_string(),
        "--fleet".into(),
        if fleet.exists() {
            fleet.to_string_lossy().into_owned()
        } else {
            "auto".into()
        },
    ]);
    (args, b.kind == "raw")
}

fn spawn_bus_pump(cfg: &ServeCfg, mgr: &mut BusManager, b: &BusCfg) -> Result<(), String> {
    /* ALL cyclic bus pumping is in-process in the PLC itself
    (--ec-buses) — raw NICs and udp slave-chain links alike.  There
    is no external cyclic pump to spawn; the standalone tplc-ec-pump
    binary remains for discovery scans and legacy/direct use only.
    bus_start only needs the config in buses.json; the PLC picks it
    up within ~2 s on its own re-read. */
    if b.kind == "raw" || b.kind == "udp" {
        return Ok(());
    }
    let pump = cfg
        .ecpump
        .clone()
        .or_else(|| cfg.tools.find("tplc-ec-pump"))
        .ok_or_else(|| "tplc-ec-pump binary not found".to_string())?;
    let (args, raw) = bus_pump_args(cfg, b);
    let dir = bus_dir(cfg, &b.name);
    std::fs::create_dir_all(&dir).map_err(|e| format!("bus dir: {e}"))?;
    /* fresh log per spawn — an append-only log accumulates stale
    failures from previous runs and the tail then misleads the very
    diagnostics it feeds.  Append mode + cloned handles so stdout
    and stderr interleave correctly (O_APPEND writes atomically at
    end-of-file).  stdout MUST be captured: Tether's TETHER_LOG
    diagnostics (interface-not-found, permission errors, slave
    tables) are printf-based and go to stdout, not stderr.      */
    let logpath = dir.join("pump.log");
    let _ = std::fs::write(&logpath, "");
    let logfile = std::fs::OpenOptions::new()
        .create(true)
        .append(true)
        .open(&logpath)
        .ok();
    let logout = logfile
        .as_ref()
        .and_then(|f| f.try_clone().ok())
        .map(Stdio::from)
        .unwrap_or_else(|| Stdio::null());
    let logerr = logfile.map(Stdio::from).unwrap_or_else(|| Stdio::null());
    let runec = crate::tools::which_on_path("runec");
    let via_runec = if raw {
        match raw_cap_route(&pump, runec.as_deref()) {
            RawCapRoute::Direct => false,
            RawCapRoute::Runec => true,
            RawCapRoute::Missing => return Err(raw_cap_guidance(&pump, &b.iface)),
        }
    } else {
        false
    };
    let child = if via_runec {
        Command::new("runec")
            .arg(&pump)
            .args(&args)
            .stdout(logout)
            .stderr(logerr)
            .spawn()
    } else {
        Command::new(&pump)
            .args(&args)
            .stdout(logout)
            .stderr(logerr)
            .spawn()
    };
    let mut child = match child {
        Ok(c) => c,
        Err(e) => return Err(format!("tplc-ec-pump spawn failed ({e})")),
    };
    // startup grace: a pump that dies on link/bring-up errors exits
    // within a few hundred ms (link open, discovery, fleet resolve) —
    // catch it here so bus_start reports the failure instead of a
    // phantom "running" entry, WITH the pump's own error text inline.
    for _ in 0..60 {
        match child.try_wait() {
            Ok(Some(_)) => {
                let code = child.try_wait().ok().flatten().and_then(|s| s.code());
                mgr.exits.insert(b.name.clone(), code.unwrap_or(-1));
                let tail = pump_log_tail(&dir, 2048);
                return Err(format!(
                    "tplc-ec-pump for bus '{}' exited at startup (code {:?}):\n{}",
                    b.name,
                    code,
                    if tail.is_empty() {
                        format!("(no pump output — see {}/pump.log)", dir.display())
                    } else {
                        tail
                    }
                ));
            }
            Ok(None) => std::thread::sleep(std::time::Duration::from_millis(10)),
            Err(_) => break,
        }
    }
    mgr.procs.insert(b.name.clone(), child);
    let r = mgr.restart.entry(b.name.clone()).or_default();
    r.spawned_at = Some(std::time::Instant::now());
    r.next_at = None;
    Ok(())
}

/// Last `max` bytes of a bus's pump.log — the pump's own diagnostics,
/// inlined into errors/status so users never have to open the file
/// to learn what failed.
pub(crate) fn pump_log_tail(dir: &Path, max: usize) -> String {
    let Ok(data) = std::fs::read(dir.join("pump.log")) else {
        return String::new();
    };
    let start = data.len().saturating_sub(max);
    /* don't split a utf8 char at the cut boundary */
    let mut s = start;
    while s < data.len() && (data[s] & 0xC0) == 0x80 {
        s += 1;
    }
    String::from_utf8_lossy(&data[s..]).trim().to_string()
}

/* ---- meta-ops ---- */

/// Merge pump running/exit status into a bus entry json — and when
/// the pump died, attach the pump.log tail so the failure reason is
/// visible in bus_list/GET /bus without opening files.
fn attach_pump_status(e: &mut serde_json::Value, mgr: &mut BusManager, name: &str, dir: &Path) {
    let st = pump_status(mgr, name);
    let exited = st.get("exit").is_some();
    if let Some(m) = e.as_object_mut() {
        m.extend(st.as_object().unwrap().clone());
        if exited {
            let tail = pump_log_tail(dir, 1024);
            if !tail.is_empty() {
                m.insert("logtail".into(), serde_json::Value::String(tail));
            }
        }
    }
}

/// Read and assess the pump's live `.state` heartbeat artifact.
/// The heartbeat is rewritten once per second while the pump cycles —
/// its age IS the wire-health signal: fresh means frames flow, stale
/// means the outputs you see in the image are not reaching hardware.
/// Returns (state_json, assessment) where assessment is one of
/// live / stale / dead / absent.
pub(crate) fn pump_live_state(dir: &Path) -> (Option<serde_json::Value>, &'static str) {
    let raw = match std::fs::read_to_string(dir.join(".state")) {
        Ok(r) => r,
        Err(_) => return (None, "absent"),
    };
    let v: serde_json::Value = match serde_json::from_str(&raw) {
        Ok(v) => v,
        Err(_) => return (None, "absent"),
    };
    let ts = v.get("ts").and_then(|t| t.as_u64()).unwrap_or(0);
    let now = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0);
    let age_ms = now.saturating_sub(ts);
    /* tolerate slow writeout/scheduling jitter but catch a dead pump
    fast — 3s at 1Hz heartbeat means roughly two missed writes */
    let assessment = if age_ms < 3_000 {
        "live"
    } else if age_ms < 30_000 {
        "stale"
    } else {
        "dead"
    };
    let mut out = v.clone();
    if let Some(m) = out.as_object_mut() {
        m.insert("age_ms".into(), serde_json::json!(age_ms));
    }
    (Some(out), assessment)
}

fn bus_entry(cfg: &ServeCfg, mgr: &mut BusManager, b: &BusCfg) -> serde_json::Value {
    let dir = bus_dir(cfg, &b.name);
    let has = |f: &str| dir.join(f).exists();
    let mut e = serde_json::json!({
        "name": b.name,
        "kind": b.kind,
        "peer": b.peer,
        "port": b.port,
        "iface": b.iface,
        "hz": b.hz,
        "enabled": b.enabled,
        "simdir": dir.to_string_lossy(),
        "scanned": has(".topology") || has(".fleet") || has(".bus"),
        "configured": true,
    });
    attach_pump_status(&mut e, mgr, &b.name, &dir);
    let (state, health) = pump_live_state(&dir);
    if let Some(m) = e.as_object_mut() {
        if let Some(st) = state {
            m.insert("state".into(), st);
        }
        if b.kind == "raw" || b.kind == "udp" {
            /* There is intentionally no serve child process: the pump
            thread lives inside tether-plc.  Report that explicitly
            and derive `running` from the fresh in-process .state
            heartbeat rather than claiming a missing child means the
            bus is down. */
            m.insert("inprocess".into(), serde_json::json!(true));
            if !b.enabled {
                m.insert("running".into(), serde_json::json!(false));
                m.insert("wire".into(), serde_json::json!("disabled"));
            } else {
                m.insert("running".into(), serde_json::json!(health == "live"));
                m.insert("wire".into(), serde_json::Value::String(health.into()));
            }
        } else {
            m.insert("wire".into(), serde_json::Value::String(health.into()));
        }
    }
    e
}

/// `bus_list` — configured buses + unmanaged artifact dirs under
/// simdir (pumps run outside serve land here too).
pub(crate) fn do_bus_list(cfg: &ServeCfg, _req: &serde_json::Value) -> serde_json::Value {
    let mut mgr = cfg.buses.lock().unwrap();
    reap(&mut mgr);
    let configs = load_bus_configs(cfg, &mut mgr);
    let mut buses: Vec<serde_json::Value> = configs
        .iter()
        .map(|b| bus_entry(cfg, &mut mgr, b))
        .collect();
    let known: std::collections::HashSet<&str> = configs.iter().map(|b| b.name.as_str()).collect();
    if let Ok(rd) = std::fs::read_dir(&cfg.simdir) {
        for e in rd.flatten().take(128) {
            let p = e.path();
            if !p.is_dir() {
                continue;
            }
            let name = e.file_name().to_string_lossy().into_owned();
            if name.starts_with('.') || known.contains(name.as_str()) {
                continue;
            }
            let has_art = [".topology", ".fleet", ".bus"]
                .iter()
                .any(|f| p.join(f).exists());
            if !has_art {
                continue;
            }
            buses.push(serde_json::json!({
                "name": name,
                "configured": false,
                "simdir": p.to_string_lossy(),
                "scanned": true,
                "running": false,
            }));
        }
    }
    serde_json::json!({ "buses": buses, "simdir": cfg.simdir.to_string_lossy() })
}

/// `bus_save` — upsert a bus config {name,kind,peer,port,iface,hz};
/// restarts the pump when the link config changed.
pub(crate) fn do_bus_save(
    cfg: &ServeCfg,
    req: &serde_json::Value,
) -> Result<serde_json::Value, String> {
    let name = req.get("name").and_then(|v| v.as_str()).unwrap_or("");
    if !valid_bus_name(name) {
        return Err("bus name must be 1-32 chars of [A-Za-z0-9_.-], no leading '.'".into());
    }
    let kind = req.get("kind").and_then(|v| v.as_str()).unwrap_or("");
    let explicit_enabled = req.get("enabled").and_then(|v| v.as_bool());
    let mut b = BusCfg {
        name: name.to_string(),
        kind: kind.to_string(),
        peer: req
            .get("peer")
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .into(),
        port: req.get("port").and_then(|v| v.as_u64()).unwrap_or(34980) as u16,
        iface: req
            .get("iface")
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .into(),
        hz: req.get("hz").and_then(|v| v.as_u64()).unwrap_or(500) as u32,
        enabled: true,
    };
    match b.kind.as_str() {
        "udp" if !b.peer.is_empty() => {}
        "raw" if !b.iface.is_empty() => {}
        _ => return Err("bus needs a link: kind 'udp' + peer, or kind 'raw' + iface".into()),
    }
    let mut mgr = cfg.buses.lock().unwrap();
    let mut configs = load_bus_configs(cfg, &mut mgr);
    let old = configs.iter().find(|c| c.name == b.name).cloned();
    /* bus_save edits link/config, not lifecycle: preserve the current
    enabled state unless the caller explicitly passes one.  This
    keeps an I/O-map save from silently restarting a stopped bus. */
    b.enabled = explicit_enabled
        .or_else(|| old.as_ref().map(|o| o.enabled))
        .unwrap_or(true);
    let was_running = mgr.procs.contains_key(&b.name);
    let link_changed = old.as_ref().map(|o| {
        (
            o.kind.as_str(),
            o.peer.as_str(),
            o.port,
            o.iface.as_str(),
            o.hz,
        )
    }) != Some((
        b.kind.as_str(),
        b.peer.as_str(),
        b.port,
        b.iface.as_str(),
        b.hz,
    ));
    configs.retain(|c| c.name != b.name);
    configs.push(b.clone());
    save_bus_configs(cfg, &mut mgr, &configs)?;
    // a running pump keeps its old link args — restart it on change so
    // the daemon follows the saved config.
    if was_running && link_changed {
        stop_bus(&mut mgr, &b.name);
        if let Err(e) = spawn_bus_pump(cfg, &mut mgr, &b) {
            return Err(format!(
                "bus '{}' saved but pump restart failed: {e}",
                b.name
            ));
        }
    }
    Ok(serde_json::json!({ "saved": b.name, "restarted": was_running && link_changed }))
}

/// `bus_delete` — stop the pump and drop the config. Named-bus dirs and
/// artifacts stay on disk; the root bus has no dir of its own, so its
/// artifacts are purged to make the default bus actually disappear.
pub(crate) fn do_bus_delete(
    cfg: &ServeCfg,
    req: &serde_json::Value,
) -> Result<serde_json::Value, String> {
    let name = req.get("name").and_then(|v| v.as_str()).unwrap_or("");
    let mut mgr = cfg.buses.lock().unwrap();
    let mut configs = load_bus_configs(cfg, &mut mgr);
    let had = configs.iter().any(|c| c.name == name);
    configs.retain(|c| c.name != name);
    save_bus_configs(cfg, &mut mgr, &configs)?;
    let stopped = stop_bus(&mut mgr, name);
    let purged = if name == "default" {
        purge_default_bus_artifacts(cfg)
    } else {
        false
    };
    Ok(serde_json::json!({
        "deleted": name,
        "existed": had || stopped || purged,
        "stopped": stopped,
        "purged": purged,
    }))
}

fn purge_default_bus_artifacts(cfg: &ServeCfg) -> bool {
    let mut removed = false;
    for f in [".fleet", ".topology", ".bus", "pump.log"] {
        if std::fs::remove_file(cfg.simdir.join(f)).is_ok() {
            removed = true;
        }
    }
    if let Ok(rd) = std::fs::read_dir(&cfg.simdir) {
        for e in rd.flatten().take(4096) {
            let p = e.path();
            let is_endpoint =
                p.is_file() && matches!(p.extension().and_then(|x| x.to_str()), Some("tx" | "rx"));
            if is_endpoint && std::fs::remove_file(&p).is_ok() {
                removed = true;
            }
        }
    }
    removed
}

/// Persist the desired enabled/disabled state for one configured bus.
/// Returns true when the state actually changed.
fn set_bus_enabled(
    cfg: &ServeCfg,
    mgr: &mut BusManager,
    name: &str,
    enabled: bool,
) -> Result<bool, String> {
    let mut configs = load_bus_configs(cfg, mgr);
    let Some(ix) = configs.iter().position(|c| c.name == name) else {
        return Err(format!("unknown bus '{name}' — bus_save it first"));
    };
    if configs[ix].enabled == enabled {
        return Ok(false);
    }
    configs[ix].enabled = enabled;
    save_bus_configs(cfg, mgr, &configs)?;
    Ok(true)
}

/// `bus_start` — enable cyclic data for a configured bus.  udp buses
/// spawn a managed pump here; raw buses are picked up by the PLC's
/// in-process pump on its next buses.json re-read.
pub(crate) fn do_bus_start(
    cfg: &ServeCfg,
    req: &serde_json::Value,
) -> Result<serde_json::Value, String> {
    let name = req.get("name").and_then(|v| v.as_str()).unwrap_or("");
    let mut mgr = cfg.buses.lock().unwrap();
    reap(&mut mgr);
    let configs = load_bus_configs(cfg, &mut mgr);
    let b = configs
        .iter()
        .find(|c| c.name == name)
        .cloned()
        .ok_or_else(|| format!("unknown bus '{name}' — bus_save it first"))?;
    let was_enabled = b.enabled;
    set_bus_enabled(cfg, &mut mgr, name, true)?;
    mgr.stopped.remove(name);
    if b.kind == "raw" || b.kind == "udp" {
        return Ok(serde_json::json!({
            "started": name,
            "inprocess": true,
            "already": was_enabled,
        }));
    }
    if mgr.procs.contains_key(name) {
        return Ok(serde_json::json!({ "started": name, "already": true }));
    }
    spawn_bus_pump(cfg, &mut mgr, &b)?;
    Ok(serde_json::json!({ "started": name }))
}

/// `bus_stop` — SIGTERM the managed pump.
pub(crate) fn do_bus_stop(
    cfg: &ServeCfg,
    req: &serde_json::Value,
) -> Result<serde_json::Value, String> {
    let name = req.get("name").and_then(|v| v.as_str()).unwrap_or("");
    let mut mgr = cfg.buses.lock().unwrap();
    let configs = load_bus_configs(cfg, &mut mgr);
    let b = configs.iter().find(|c| c.name == name).cloned();
    let Some(b) = b else {
        /* historical API semantics: stopping an unknown bus is a no-op,
        not an error (unlike bus_start, which needs a saved link) */
        let stopped = stop_bus(&mut mgr, name);
        if stopped {
            mgr.stopped.insert(name.to_string());
        }
        return Ok(serde_json::json!({ "stopped": name, "was_running": stopped }));
    };
    let was_enabled = b.enabled;
    set_bus_enabled(cfg, &mut mgr, name, false)?;
    /* stopped is the in-memory supervisor gate for this serve process;
    enabled:false is the persistent gate both serve and the PLC read */
    mgr.stopped.insert(name.to_string());
    if b.kind == "raw" || b.kind == "udp" {
        return Ok(serde_json::json!({
            "stopped": name,
            "inprocess": true,
            "was_running": was_enabled,
        }));
    }
    let stopped = stop_bus(&mut mgr, name);
    Ok(serde_json::json!({ "stopped": name, "was_running": stopped }))
}

/// Kill every managed pump — called when serve exits.
pub(crate) fn stop_all_buses(cfg: &ServeCfg) {
    let mut mgr = cfg.buses.lock().unwrap();
    let names: Vec<String> = mgr.procs.keys().cloned().collect();
    for n in names {
        stop_bus(&mut mgr, &n);
    }
}

/// Upsert a bus config into buses.json without touching any running
/// pump — used for --bus seeding at startup.
pub(crate) fn upsert_bus_cfg(cfg: &ServeCfg, b: BusCfg) -> Result<(), String> {
    let mut mgr = cfg.buses.lock().unwrap();
    let mut configs = load_bus_configs(cfg, &mut mgr);
    configs.retain(|c| c.name != b.name);
    configs.push(b);
    save_bus_configs(cfg, &mut mgr, &configs)
}

/// Parse a `--bus` spec: `name=udp:peer[:port]` for a UDP slave chain,
/// `name=raw:iface` or bare `name=iface` for a raw NIC.
pub(crate) fn parse_bus_spec(spec: &str) -> Result<BusCfg, String> {
    let (name, link) = spec.split_once('=').ok_or_else(|| {
        "--bus needs name=link (e.g. cell1=eth1 or cell2=udp:192.168.1.10)".to_string()
    })?;
    if !valid_bus_name(name) {
        return Err(format!(
            "bad bus name '{name}' — [A-Za-z0-9_.-], 1-32 chars"
        ));
    }
    let mut b = BusCfg {
        name: name.to_string(),
        kind: String::new(),
        peer: String::new(),
        port: default_bus_port(),
        iface: String::new(),
        hz: default_bus_hz(),
        enabled: true,
    };
    if let Some(rest) = link.strip_prefix("udp:") {
        b.kind = "udp".into();
        /* host:port only when exactly one colon separates them —
        bare hosts and ipv6 peers pass through whole */
        if rest.matches(':').count() == 1 {
            let (h, p) = rest.split_once(':').unwrap();
            if let Ok(port) = p.parse::<u16>() {
                b.peer = h.to_string();
                b.port = port;
            } else {
                b.peer = rest.to_string();
            }
        } else {
            b.peer = rest.to_string();
        }
        if b.peer.is_empty() {
            return Err(format!("--bus {name}: udp link needs a peer host"));
        }
    } else {
        b.kind = "raw".into();
        b.iface = link.strip_prefix("raw:").unwrap_or(link).to_string();
        if b.iface.is_empty() {
            return Err(format!("--bus {name}: raw link needs an interface"));
        }
    }
    Ok(b)
}

/// Spawn managed pumps for every configured bus — called once when
/// serve boots. Failures are logged, never fatal: a bus whose NIC is
/// unplugged shouldn't take the IDE down.
/// Short human description of a bus's link for log lines — so a
/// failing autostart says WHICH interface/peer it was trying, and
/// stale saved buses are distinguishable from freshly seeded ones.
fn bus_link_desc(b: &BusCfg) -> String {
    match b.kind.as_str() {
        "raw" => format!("raw {}", b.iface),
        _ => format!("udp {}:{}", b.peer, b.port),
    }
}

pub(crate) fn autostart_buses(cfg: &ServeCfg) {
    let mut mgr = cfg.buses.lock().unwrap();
    let configs = load_bus_configs(cfg, &mut mgr);
    for b in &configs {
        if !b.enabled || mgr.procs.contains_key(&b.name) {
            continue;
        }
        let link = bus_link_desc(b);
        if b.kind == "raw" || b.kind == "udp" {
            eprintln!(
                "tplc serve: bus '{}' ({link}) enabled for in-process pumping",
                b.name
            );
            continue;
        }
        match spawn_bus_pump(cfg, &mut mgr, b) {
            Ok(()) => eprintln!("tplc serve: bus '{}' ({link}) pump started", b.name),
            Err(e) => eprintln!(
                "tplc serve: bus '{}' ({link}) autostart failed: {e}\n\
                 tplc serve:   stale bus? delete it in the IDE Discovery pane\
                 or remove it from {}/buses.json",
                b.name,
                cfg.simdir.display()
            ),
        }
    }
}

/// Watchdog: every second, reap finished pumps and respawn configured
/// buses that are down — unless the user bus_stop'ed them. EtherCAT
/// links flap (cable, coupler reset) and exchange-error storms kill
/// the pump; without this the deploy-map channels just freeze with no
/// error surfaced anywhere. Backoff lives in BusManager.restart.
pub(crate) fn spawn_bus_supervisor(cfg: &ServeCfg) {
    let cfg = cfg.clone();
    std::thread::spawn(move || loop {
        if STOP.load(Ordering::Relaxed) {
            break;
        }
        std::thread::sleep(std::time::Duration::from_secs(1));
        if STOP.load(Ordering::Relaxed) {
            break;
        }
        supervise_buses_once(&cfg);
    });
}

fn supervise_buses_once(cfg: &ServeCfg) {
    if STOP.load(Ordering::Relaxed) {
        return;
    }
    let mut mgr = cfg.buses.lock().unwrap();
    reap(&mut mgr);
    let configs = load_bus_configs(cfg, &mut mgr);
    let now = std::time::Instant::now();
    for b in configs {
        if !b.enabled
            || b.kind == "raw"
            || b.kind == "udp"
            || mgr.procs.contains_key(&b.name)
            || mgr.stopped.contains(&b.name)
        {
            continue;
        }
        if let Some(t) = mgr.restart.get(&b.name).and_then(|r| r.next_at) {
            if now < t {
                continue;
            }
        }
        let link = bus_link_desc(&b);
        match spawn_bus_pump(cfg, &mut mgr, &b) {
            Ok(()) => eprintln!("tplc serve: bus '{}' ({link}) pump respawned", b.name),
            Err(e) => {
                /* spawn-level failure (missing binary, NIC gone) —
                back off like a crash so a broken bus can't spin */
                let r = mgr.restart.entry(b.name.clone()).or_default();
                r.fails = r.fails.saturating_add(1).min(6);
                r.next_at =
                    Some(now + std::time::Duration::from_secs((1u64 << r.fails.min(5)).min(30)));
                eprintln!("tplc serve: bus '{}' ({link}) respawn failed: {e}", b.name);
            }
        }
    }
}

/* ---- GET /bus payload ---- */

/// Per-bus artifact entries for GET /bus: every immediate subdir of
/// simdir holding pump artifacts, plus config/running status.
pub(crate) fn bus_artifact_entries(cfg: &ServeCfg) -> Vec<serde_json::Value> {
    let mut mgr = cfg.buses.lock().unwrap();
    reap(&mut mgr);
    let configs = load_bus_configs(cfg, &mut mgr);
    let mut out = Vec::new();
    let mut seen = std::collections::HashSet::new();
    for b in &configs {
        let dir = bus_dir(cfg, &b.name);
        seen.insert(b.name.clone());
        let rd = |f: &str| -> serde_json::Value {
            match std::fs::read_to_string(dir.join(f)) {
                Ok(s) if !s.is_empty() => serde_json::Value::String(s),
                _ => serde_json::Value::Null,
            }
        };
        let mut e = serde_json::json!({
            "name": b.name,
            "kind": b.kind,
            "peer": b.peer,
            "port": b.port,
            "iface": b.iface,
            "hz": b.hz,
            "enabled": b.enabled,
            "configured": true,
            "topology": rd(".topology"),
            "fleet": rd(".fleet"),
            "bus": rd(".bus"),
        });
        attach_pump_status(&mut e, &mut mgr, &b.name, &dir);
        let (state, health) = pump_live_state(&dir);
        if let Some(m) = e.as_object_mut() {
            if let Some(st) = state {
                m.insert("state".into(), st);
            }
            if b.kind == "raw" || b.kind == "udp" {
                /* No serve child exists for a raw/udp bus — the pump
                thread lives inside tether-plc.  Derive `running`
                from the fresh in-process .state heartbeat so GET /bus
                agrees with bus_list and the physical wire, instead
                of reporting "stopped" while the PLC is exchanging. */
                m.insert("inprocess".into(), serde_json::json!(true));
                if !b.enabled {
                    m.insert("running".into(), serde_json::json!(false));
                    m.insert("wire".into(), serde_json::json!("disabled"));
                } else {
                    m.insert("running".into(), serde_json::json!(health == "live"));
                    m.insert("wire".into(), serde_json::Value::String(health.into()));
                }
            } else {
                m.insert("wire".into(), serde_json::Value::String(health.into()));
            }
        }
        out.push(e);
    }
    /* unmanaged dirs with artifacts (external pumps) */
    if let Ok(rd) = std::fs::read_dir(&cfg.simdir) {
        for e in rd.flatten().take(128) {
            let p = e.path();
            if !p.is_dir() {
                continue;
            }
            let name = e.file_name().to_string_lossy().into_owned();
            /* "default" is reserved for the root bus — a stray
            <simdir>/default dir would shadow nothing but confuse
            the listing, so don't surface it as a bus. */
            if name.starts_with('.') || name == "default" || seen.contains(&name) {
                continue;
            }
            let rd = |f: &str| -> serde_json::Value {
                match std::fs::read_to_string(p.join(f)) {
                    Ok(s) if !s.is_empty() => serde_json::Value::String(s),
                    _ => serde_json::Value::Null,
                }
            };
            let (state, health) = pump_live_state(&p);
            if rd(".topology").is_null()
                && rd(".fleet").is_null()
                && rd(".bus").is_null()
                && state.is_none()
            {
                continue;
            }
            let mut ue = serde_json::json!({
                "name": name,
                "configured": false,
                "wire": health,
                "topology": rd(".topology"),
                "fleet": rd(".fleet"),
                "bus": rd(".bus"),
            });
            if let Some(st) = state {
                ue.as_object_mut().unwrap().insert("state".into(), st);
            }
            out.push(ue);
        }
    }
    out
}

/// Merged .bus catalog text for map validation: root .bus endpoints
/// unprefixed + each bus dir's .bus prefixed "<bus>/<endpoint>".
/// Mirrors the bridge's load_bus_catalog so client-side checks agree.
pub(crate) fn merged_bus_catalog(cfg: &ServeCfg) -> String {
    let mut out = String::new();
    if let Ok(t) = std::fs::read_to_string(cfg.simdir.join(".bus")) {
        out.push_str(&t);
        if !out.ends_with('\n') {
            out.push('\n');
        }
    }
    if let Ok(rd) = std::fs::read_dir(&cfg.simdir) {
        for e in rd.flatten().take(128) {
            let p = e.path();
            if !p.is_dir() {
                continue;
            }
            let name = e.file_name().to_string_lossy().into_owned();
            if name.starts_with('.') {
                continue;
            }
            if let Ok(t) = std::fs::read_to_string(p.join(".bus")) {
                for line in t.lines() {
                    let h = line.find('#');
                    let l = if let Some(h) = h { &line[..h] } else { line };
                    let l = l.trim();
                    if l.is_empty() {
                        continue;
                    }
                    let mut t2 = l.split_whitespace();
                    let (dir, key, size) = match (t2.next(), t2.next(), t2.next()) {
                        (Some(d @ ("tx" | "rx")), Some(k), Some(s)) => (d, k, s),
                        _ => continue,
                    };
                    out.push_str(&format!("{} {}/{} {}\n", dir, name, key, size));
                }
            }
        }
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    fn test_cfg() -> (ServeCfg, PathBuf) {
        let dir =
            std::env::temp_dir().join(format!("tplc_bus_test_{}_{}", std::process::id(), unique()));
        std::fs::create_dir_all(&dir).unwrap();
        let cfg = ServeCfg {
            project_root: Arc::new(Mutex::new(None)),
            ctl_sock: String::new(),
            bind: "127.0.0.1".into(),
            port: 0,
            tplcc: None,
            tplccd: None,
            tplc_io: None,
            libdirs: vec![],
            webui: None,
            packages: None,
            pkgs_for_io: vec![],
            spawn_io: false,
            io_port_hint: 0,
            sim: None,
            plc: None,
            ecpump: None,
            tools: Tools::default(),
            simdir: dir.clone(),
            buses: Arc::new(Mutex::new(BusManager::default())),
            auto_rt: false,
            last_pkg: Arc::new(Mutex::new(None)),
            deployed_pkg: Arc::new(Mutex::new(None)),
            rt: Arc::new(Mutex::new(RtSup::default())),
            remote: Arc::new(Mutex::new(RemoteManager::default())),
            remote_ops: Arc::new(Mutex::new(())),
        };
        (cfg, dir)
    }

    #[test]
    fn bus_specs_parse() {
        let b = parse_bus_spec("cell1=eth1").unwrap();
        assert_eq!(b.kind, "raw");
        assert_eq!(b.iface, "eth1");

        let b = parse_bus_spec("cell1=raw:enp3s0").unwrap();
        assert_eq!(b.kind, "raw");
        assert_eq!(b.iface, "enp3s0");

        let b = parse_bus_spec("cell2=udp:192.168.1.10").unwrap();
        assert_eq!(b.kind, "udp");
        assert_eq!(b.peer, "192.168.1.10");
        assert_eq!(b.port, 34980);

        let b = parse_bus_spec("cell2=udp:192.168.1.10:34981").unwrap();
        assert_eq!(b.peer, "192.168.1.10");
        assert_eq!(b.port, 34981);

        /* ipv6 peers pass through whole — no host:port misparsing */
        let b = parse_bus_spec("c=udp:::1").unwrap();
        assert_eq!(b.peer, "::1");
        assert_eq!(b.port, 34980);

        assert!(parse_bus_spec("noeq").is_err());
        assert!(parse_bus_spec("bad/name=eth1").is_err());
        assert!(parse_bus_spec("c=udp:").is_err());
        assert!(parse_bus_spec("c=raw:").is_err());
    }

    #[test]
    fn bus_names_validate() {
        assert!(valid_bus_name("cell1"));
        assert!(valid_bus_name("a.b-c_d"));
        assert!(valid_bus_name("default")); // root bus config name
        assert!(!valid_bus_name(""));
        assert!(!valid_bus_name(".hidden"));
        assert!(!valid_bus_name("a/b"));
        assert!(!valid_bus_name(&"x".repeat(33)));
    }

    #[test]
    fn bus_dir_maps_default_to_root() {
        let (cfg, dir) = test_cfg();
        assert_eq!(bus_dir(&cfg, "default"), dir);
        assert_eq!(bus_dir(&cfg, "cell1"), dir.join("cell1"));
    }

    #[test]
    fn merged_catalog_prefixes_named_buses() {
        let (cfg, dir) = test_cfg();
        std::fs::write(
            dir.join(".bus"),
            "# root catalog\ntx el1004.c1 1\nrx el2004.c1 1\n\nbogus line\n",
        )
        .unwrap();
        let sub = dir.join("cell1");
        std::fs::create_dir_all(&sub).unwrap();
        std::fs::write(
            sub.join(".bus"),
            "tx el1004.c1 1\n# comment\nrx el3104.c1 8\n",
        )
        .unwrap();
        /* hidden dirs are skipped like the bridge's loader */
        let hid = dir.join(".git");
        std::fs::create_dir_all(&hid).unwrap();
        std::fs::write(hid.join(".bus"), "tx nope.c1 1\n").unwrap();

        let merged = merged_bus_catalog(&cfg);
        assert!(merged.contains("tx el1004.c1 1"));
        assert!(merged.contains("rx el2004.c1 1"));
        assert!(merged.contains("tx cell1/el1004.c1 1"));
        assert!(merged.contains("rx cell1/el3104.c1 8"));
        /* root .bus passes through verbatim (comments included — the
        bridge parser tolerates them); named-bus catalogs are
        re-serialized without comments */
        assert!(merged.contains("# root catalog"));
        assert!(!merged.contains("cell1/# comment"));
        assert!(!merged.contains("nope"));
    }

    #[test]
    fn bus_save_list_delete_roundtrip() {
        let (cfg, _dir) = test_cfg();
        let req = serde_json::json!({
            "name": "cell1", "kind": "udp",
            "peer": "10.0.0.2", "port": 34980, "hz": 250,
        });
        let r = do_bus_save(&cfg, &req).unwrap();
        assert_eq!(r["saved"], "cell1");
        assert_eq!(r["restarted"], false);

        /* invalid names and missing links are rejected */
        assert!(do_bus_save(
            &cfg,
            &serde_json::json!({"name": "bad/name", "kind": "udp", "peer": "x"})
        )
        .is_err());
        assert!(do_bus_save(&cfg, &serde_json::json!({"name": "ok1", "kind": "udp"})).is_err());

        let list = do_bus_list(&cfg, &serde_json::json!({}));
        let buses = list["buses"].as_array().unwrap();
        assert_eq!(buses.len(), 1);
        assert_eq!(buses[0]["name"], "cell1");
        assert_eq!(buses[0]["kind"], "udp");
        assert_eq!(buses[0]["peer"], "10.0.0.2");
        assert_eq!(buses[0]["port"], 34980);
        assert_eq!(buses[0]["hz"], 250);
        assert_eq!(buses[0]["running"], false);

        /* upsert replaces, delete drops */
        do_bus_save(
            &cfg,
            &serde_json::json!({"name": "cell1", "kind": "raw", "iface": "eth0"}),
        )
        .unwrap();
        let list = do_bus_list(&cfg, &serde_json::json!({}));
        assert_eq!(list["buses"][0]["kind"], "raw");
        assert_eq!(list["buses"][0]["iface"], "eth0");

        do_bus_delete(&cfg, &serde_json::json!({"name": "cell1"})).unwrap();
        let list = do_bus_list(&cfg, &serde_json::json!({}));
        assert!(list["buses"].as_array().unwrap().is_empty());
    }

    #[test]
    fn default_bus_delete_purges_root_artifacts_only() {
        let (cfg, dir) = test_cfg();
        do_bus_save(
            &cfg,
            &serde_json::json!({"name": "default", "kind": "raw", "iface": "eth0"}),
        )
        .unwrap();
        for f in [
            ".fleet",
            ".topology",
            ".bus",
            "pump.log",
            "el1004.c1.tx",
            "el2004.c1.rx",
        ] {
            std::fs::write(dir.join(f), "artifact").unwrap();
        }
        std::fs::write(dir.join("keep.txt"), "keep").unwrap();
        let sub = dir.join("cell1");
        std::fs::create_dir_all(&sub).unwrap();
        std::fs::write(sub.join(".bus"), "tx el1004.c1 1\n").unwrap();

        let r = do_bus_delete(&cfg, &serde_json::json!({"name": "default"})).unwrap();
        assert_eq!(r["deleted"], "default");
        assert_eq!(r["purged"], true);
        for f in [
            ".fleet",
            ".topology",
            ".bus",
            "pump.log",
            "el1004.c1.tx",
            "el2004.c1.rx",
        ] {
            assert!(!dir.join(f).exists(), "{f} should be purged");
        }
        assert!(dir.join("keep.txt").exists());
        assert!(sub.join(".bus").exists());
        let list = do_bus_list(&cfg, &serde_json::json!({}));
        assert!(list["buses"]
            .as_array()
            .unwrap()
            .iter()
            .all(|b| b["name"] != "default"));
    }

    #[test]
    fn artifact_entries_cover_configured_and_unmanaged() {
        let (cfg, dir) = test_cfg();
        do_bus_save(
            &cfg,
            &serde_json::json!({"name": "cell1", "kind": "udp", "peer": "p"}),
        )
        .unwrap();
        /* unmanaged pump dir with artifacts but no config */
        let ext = dir.join("extbus");
        std::fs::create_dir_all(&ext).unwrap();
        std::fs::write(ext.join(".topology"), "[]").unwrap();
        /* empty dir must not surface */
        std::fs::create_dir_all(dir.join("empty")).unwrap();

        let entries = bus_artifact_entries(&cfg);
        let names: Vec<&str> = entries.iter().filter_map(|e| e["name"].as_str()).collect();
        assert!(names.contains(&"cell1"));
        assert!(names.contains(&"extbus"));
        assert!(!names.contains(&"empty"));
        let ext_e = entries.iter().find(|e| e["name"] == "extbus").unwrap();
        assert_eq!(ext_e["configured"], false);
        let cfg_e = entries.iter().find(|e| e["name"] == "cell1").unwrap();
        assert_eq!(cfg_e["configured"], true);
        assert_eq!(cfg_e["topology"], serde_json::Value::Null);
    }

    #[test]
    fn raw_inprocess_bus_uses_live_state_heartbeat() {
        let (cfg, dir) = test_cfg();
        do_bus_save(
            &cfg,
            &serde_json::json!({"name": "cell1", "kind": "raw", "iface": "eth0"}),
        )
        .unwrap();
        let bdir = dir.join("cell1");
        std::fs::create_dir_all(&bdir).unwrap();
        let now = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_millis();
        std::fs::write(
            bdir.join(".state"),
            format!(
                "{{\"v\":1,\"ts\":{now},\"cycles\":7,\"errors\":0,\"hz\":0,\
                 \"inprocess\":true,\"link\":true,\"endpoints\":[]}}"
            ),
        )
        .unwrap();

        let entries = bus_artifact_entries(&cfg);
        let e = entries.iter().find(|e| e["name"] == "cell1").unwrap();
        assert_eq!(e["running"], true);
        assert_eq!(e["wire"], "live");
        assert_eq!(e["inprocess"], true);

        /* disabled is the persistent bus_stop gate — a stale/live
        artifact must not make a stopped bus look running */
        do_bus_stop(&cfg, &serde_json::json!({"name": "cell1"})).unwrap();
        let entries = bus_artifact_entries(&cfg);
        let e = entries.iter().find(|e| e["name"] == "cell1").unwrap();
        assert_eq!(e["running"], false);
        assert_eq!(e["wire"], "disabled");
    }

    #[test]
    fn exited_bus_surfaces_pump_log_tail() {
        let (cfg, dir) = test_cfg();
        do_bus_save(
            &cfg,
            &serde_json::json!({"name": "cell1", "kind": "raw", "iface": "eth9"}),
        )
        .unwrap();
        /* simulate a pump that died at startup: exit code + pump.log */
        let bdir = dir.join("cell1");
        std::fs::create_dir_all(&bdir).unwrap();
        let long = "x".repeat(3000);
        std::fs::write(
            bdir.join("pump.log"),
            format!("{long}\ntplc-ec-pump: bind AF_PACKET on 'eth9' failed: no such interface\n"),
        )
        .unwrap();
        {
            let mut mgr = cfg.buses.lock().unwrap();
            mgr.exits.insert("cell1".into(), 1);
        }
        let entries = bus_artifact_entries(&cfg);
        let e = entries.iter().find(|e| e["name"] == "cell1").unwrap();
        assert_eq!(e["running"], false);
        assert_eq!(e["exit"], 1);
        let tail = e["logtail"].as_str().expect("logtail attached");
        assert!(tail.contains("bind AF_PACKET on 'eth9' failed"));
        /* tail is capped — the 3000 filler chars are cut off */
        assert!(tail.len() < 2048 + 128);
    }

    #[test]
    fn pump_log_tail_handles_missing_and_utf8() {
        let dir = std::env::temp_dir().join(format!(
            "tplc_tail_test_{}_{}",
            std::process::id(),
            unique()
        ));
        std::fs::create_dir_all(&dir).unwrap();
        /* missing file → empty */
        assert!(pump_log_tail(&dir, 100).is_empty());
        /* utf8 boundary: cut must not split a multibyte char */
        let mut s = "a".repeat(90);
        s.push_str("héllo wörld — ünïcode");
        std::fs::write(dir.join("pump.log"), &s).unwrap();
        let t = pump_log_tail(&dir, 30);
        assert!(t.ends_with("ünïcode"));
        assert!(!t.contains('\u{FFFD}'));
    }
}
