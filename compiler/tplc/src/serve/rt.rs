//! Auto runtime supervision for `tplc serve`.
//!
//! When the user did NOT point serve at an explicit target (no --ctl,
//! no TPLC_CTL_SOCK), serve manages its own tether-plc on the resolved
//! ctl socket:
//!
//!   * backend down + a compiled package is known → spawn
//!     `tether-plc --image … --package … --ctl <sock>` (same shape
//!     `tplc dev` uses), so the first build & deploy just works;
//!   * runtime exits/crashes → respawn with exponential backoff;
//!   * runtime alive but ctl silent >30s → treated as hung, killed
//!     and respawned.
//!
//! The ws layer never spawns — it only waits (bounded) for the ctl
//! socket to appear; this thread owns the whole lifecycle so multiple
//! browser tabs can't double-spawn.

use super::*;
use std::os::unix::process::CommandExt;
use std::time::{Duration, Instant};

/// Mutable supervisor state — one per ServeCfg, touched only by the
/// supervisor thread and (read-only-ish) by ws writers via try_wait
/// nowhere else.  Kept behind the cfg's Arc<Mutex> for uniformity.
pub(crate) struct RtSup {
    /// Our spawned tether-plc, while it lives.
    pub child: Option<Child>,
    /// Earliest instant the next spawn attempt is allowed (backoff).
    pub next_spawn: Instant,
    /// Consecutive spawn→death cycles; drives backoff, resets on health.
    pub crashes: u32,
    /// First instant the ctl probe failed — hung-runtime detection.
    pub down_since: Option<Instant>,
    /// Set once a spawn was attempted with no tether-plc/tplc-image —
    /// log the reason a single time instead of every tick.
    pub warned_missing: bool,
    /// First spawn boots --stopped: a fresh runtime has nothing to
    /// preserve, so the first deploy doesn't hit the "replaces the
    /// running program" confirm.  Crash-restarts spawn RUNNING to
    /// resume the program that was live.
    pub spawned_once: bool,
    /// `child` is tether-plc-bridge (not tether-plc): it owns the image
    /// shm, supervises the plc child, and runs the deploy map.  Kill
    /// semantics differ — the bridge must get SIGTERM so it can stop
    /// its plc child and unlink the shm before we respawn.
    pub child_is_bridge: bool,
    /// A DEPLOY_COMMIT succeeded through the ctl proxy — the deployed
    /// package's DEPLOY_MAP section may differ from the map the
    /// running bridge was spawned with.
    pub map_dirty: bool,
    /// Hash of the deploy-map text the running bridge got at spawn
    /// (0 = spawned without a map / legacy plc child).
    pub spawned_map_hash: u64,
    /// SIGTERM was sent to the bridge child — escalate to SIGKILL if
    /// it hasn't exited within the grace window.
    pub term_at: Option<Instant>,
    /// The current child exit is an intentional restart (map change or
    /// graceful hung-stop) — reap it without crash accounting.
    pub restart_pending: bool,
    /// Consecutive bridge children that died seconds after spawn
    /// (bad map, missing bus catalog) — after a few, fall back to a
    /// plain tether-plc so the program still runs without I/O.
    pub bridge_fails: u32,
    /// When the current child was spawned — fast-death detection.
    pub spawned_at: Option<Instant>,
    /// Bridge mode gave up after repeated fast failures.
    pub bridge_disabled: bool,
    /// Serve is shutting down — the supervisor must not respawn while
    /// stop_runtime is reaping the current child.
    pub stopping: bool,
    /// The next spawn must leave the program RUNNING.  Set when a
    /// PROG_START-triggered deploy-map drift forces a runtime restart:
    /// the user just asked the program to run, so the replacement
    /// runtime must not come back `--stopped`.
    pub run_after_spawn: bool,
}

impl Default for RtSup {
    fn default() -> Self {
        Self {
            child: None,
            next_spawn: Instant::now(),
            crashes: 0,
            down_since: None,
            warned_missing: false,
            spawned_once: false,
            child_is_bridge: false,
            map_dirty: false,
            spawned_map_hash: 0,
            term_at: None,
            restart_pending: false,
            bridge_fails: 0,
            spawned_at: None,
            bridge_disabled: false,
            stopping: false,
            run_after_spawn: false,
        }
    }
}

/// Exponential backoff between spawn attempts after a crash:
/// 1s, 2s, 4s … capped at 30s.  `crashes` counts completed death cycles.
fn backoff(crashes: u32) -> Duration {
    let shift = crashes.min(5);
    Duration::from_millis(1000 << shift).min(Duration::from_secs(30))
}

/// How long a live-but-silent child gets before we call it hung.
const HUNG_AFTER: Duration = Duration::from_secs(30);
/// Supervisor tick period.
const TICK: Duration = Duration::from_millis(400);
/// Grace window for a SIGTERMed bridge child before SIGKILL escalation
/// (the bridge's own stop path waits ~2.2s for its plc child).
const TERM_GRACE: Duration = Duration::from_secs(5);
/// A bridge child dead this soon after spawn = startup rejection
/// (map validation, missing bus catalog) — count toward bridge_fails.
const FAST_DEATH: Duration = Duration::from_secs(10);
/// DEPLOY_MAP section id. tplcc emits it for device-backed projects;
/// `pkg add-section --type 0x31` is the manual-override path.
const DEPLOY_MAP_SECTION: u32 = 0x31;

/// Extract the bridge-format deploy map embedded in a .tplc package.
/// None when the section is absent or empty — the runtime then runs
/// without I/O mapping (plain tether-plc child).
fn deploy_map_text(pkg: &[u8]) -> Option<String> {
    let p = tplc_pkg::Package::parse(pkg).ok()?;
    let sec = p.sections_of(DEPLOY_MAP_SECTION).next()?;
    let s = String::from_utf8_lossy(sec.data).trim().to_string();
    (!s.is_empty()).then_some(s)
}

fn map_hash(s: &str) -> u64 {
    use std::hash::{Hash, Hasher};
    let mut h = std::collections::hash_map::DefaultHasher::new();
    s.hash(&mut h);
    h.finish()
}

/// Package the supervisor should boot now: the frozen explicitly
/// deployed artifact when known, otherwise the latest automatic/manual
/// build used to bootstrap the initial stopped runtime.
fn boot_pkg(cfg: &ServeCfg) -> Option<Vec<u8>> {
    cfg.deployed_pkg
        .lock()
        .unwrap()
        .clone()
        .or_else(|| cfg.last_pkg.lock().unwrap().clone())
}

/// Before the first explicit deploy, automatic builds may bootstrap a
/// runtime so the ctl endpoint exists — but they must not become a
/// running program merely because that runtime process was respawned.
fn boot_extra_args(cfg: &ServeCfg, spawned_once: bool, run_after_spawn: bool) -> Vec<String> {
    boot_extra_args_for(
        spawned_once,
        cfg.deployed_pkg.lock().unwrap().is_some(),
        run_after_spawn,
    )
}

fn boot_extra_args_for(
    spawned_once: bool,
    deployed: bool,
    run_after_spawn: bool,
) -> Vec<String> {
    if run_after_spawn || (spawned_once && deployed) {
        Vec::new()
    } else {
        vec!["--stopped".to_string()]
    }
}

/// Hash of the DEPLOY_MAP section in the package a deploy committed
/// (or the bootstrap build before the first deploy). 0 when no package
/// or no map is known.
fn deployed_map_hash(cfg: &ServeCfg) -> u64 {
    let Some(pkg) = boot_pkg(cfg) else {
        return 0;
    };
    deploy_map_text(&pkg).map(|t| map_hash(&t)).unwrap_or(0)
}

/// SIGTERM the child and arm the escalation window.  For a bridge
/// child this is the clean path: it stops its plc child and releases
/// the image shm before exiting.
fn begin_graceful_stop(st: &mut RtSup) {
    if let Some(c) = st.child.as_mut() {
        unsafe {
            libc::kill(c.id() as i32, libc::SIGTERM);
        }
        st.term_at = Some(Instant::now());
        st.restart_pending = true;
    }
}

/// Reap an exited child, update crash/backoff bookkeeping, and apply
/// the bridge fast-fail fallback.
fn reap_child(st: &mut RtSup, now: Instant) {
    let exited = match st.child.as_mut() {
        Some(c) => matches!(c.try_wait(), Ok(Some(_))),
        None => return,
    };
    if !exited {
        return;
    }
    let was_bridge = st.child_is_bridge;
    let spawned_at = st.spawned_at;
    st.child = None;
    st.child_is_bridge = false;
    st.term_at = None;
    st.spawned_at = None;
    if st.restart_pending {
        /* intentional restart (map change or graceful hung-stop) —
           respawn immediately without crash accounting */
        st.restart_pending = false;
        st.next_spawn = now;
        return;
    }
    st.crashes += 1;
    if was_bridge {
        let fast = spawned_at
            .map(|t| t.elapsed() < FAST_DEATH)
            .unwrap_or(false);
        if fast {
            st.bridge_fails += 1;
            if st.bridge_fails >= 3 && !st.bridge_disabled {
                st.bridge_disabled = true;
                eprintln!(
                    "tplc serve: auto runtime: tether-plc-bridge failed \
                     {}x at startup (check its deploy map / bus catalog) \
                     — falling back to plain tether-plc; the deploy map \
                     will NOT be applied",
                    st.bridge_fails
                );
            }
        } else {
            st.bridge_fails = 0;
        }
    }
    st.next_spawn = now + backoff(st.crashes);
}

/// A SIGTERMed bridge that ignores the grace window gets SIGKILLed —
/// on its whole process group so the plc grandchild dies with it
/// instead of being orphaned onto a stale image + ctl socket.
fn escalate_term(st: &mut RtSup, now: Instant) {
    let Some(at) = st.term_at else { return };
    if at.elapsed() < TERM_GRACE {
        return;
    }
    if let Some(mut c) = st.child.take() {
        /* bridge children lead their own process group (spawn_bridge)
           — signal the group so the plc grandchild dies too; a plain
           plc child shares OUR group and only gets the direct kill */
        if st.child_is_bridge {
            unsafe {
                libc::kill(-(c.id() as i32), libc::SIGKILL);
            }
        }
        let _ = c.kill();
        let _ = c.wait();
        st.child_is_bridge = false;
        st.term_at = None;
        /* restart_pending stays set — the spawn gate below picks the
           freshest package+map on the next tick */
        st.next_spawn = now;
    } else {
        st.term_at = None;
    }
}

/// Stop the auto-managed runtime during serve shutdown.  The bridge
/// gets the same graceful path as a map-change restart — SIGTERM makes
/// it stop its plc child and release the image shm; SIGKILL is only
/// the last resort and then covers the whole bridge process group.
pub(crate) fn stop_runtime(cfg: &ServeCfg) {
    let owned = {
        let mut st = cfg.rt.lock().unwrap();
        st.stopping = true;
        st.run_after_spawn = false;
        st.next_spawn = Instant::now() + Duration::from_secs(3600);
        st.child.take().map(|c| {
            let is_bridge = st.child_is_bridge;
            st.child_is_bridge = false;
            st.term_at = None;
            st.spawned_at = None;
            st.restart_pending = false;
            unsafe {
                libc::kill(c.id() as i32, libc::SIGTERM);
            }
            (c, is_bridge)
        })
    };

    if let Some((mut child, is_bridge)) = owned {
        let deadline = Instant::now() + TERM_GRACE;
        let mut reaped = false;
        while Instant::now() < deadline {
            match child.try_wait() {
                Ok(Some(_)) => {
                    reaped = true;
                    break;
                }
                Ok(None) => std::thread::sleep(Duration::from_millis(20)),
                Err(_) => break,
            }
        }
        if !reaped {
            if is_bridge {
                unsafe {
                    libc::kill(-(child.id() as i32), libc::SIGKILL);
                }
            }
            let _ = child.kill();
            eprintln!(
                "tplc serve: auto runtime did not stop within {TERM_GRACE:?} — killed it"
            );
            let _ = child.wait();
        }
        /* A killed runtime cannot run CtlServer::close — don't leave a
           stale socket path for the next serve/dev to trip over. */
        let _ = std::fs::remove_file(&cfg.ctl_sock);
    }
    /* The supervisor stages the boot package at a serve-pid-scoped temp
       path; once shutdown begins nothing may still be reading it. */
    let pkg_file = std::env::temp_dir()
        .join(format!("tplc-serve-{}.tplc", std::process::id()));
    let _ = std::fs::remove_file(pkg_file);
}

/// Spawn tether-plc-bridge supervising a tether-plc child: the bridge
/// creates the image at the map's declared sizes, pumps the deploy map
/// against <simdir> transports, and respawns the plc on fault.
fn spawn_bridge(
    tools: &Tools,
    bridge: &Path,
    image: &str,
    map_path: &Path,
    simdir: &Path,
    pkg_file: &Path,
    ctl: &str,
    extra: &[String],
    cwd: Option<&Path>,
) -> Result<Child, String> {
    let plc = tools.require("tether-plc")?;
    /* In-process EtherCAT: ALL cyclic bus pumping lives inside the
       PLC itself (--ec-buses) — raw NICs and udp slave-chain links
       alike.  The bridge must never copy pdo channels through files:
       no external pump writes them, and copying would fight the
       in-process pump thread for the %I/%Q regions.  `--skip-pdo all`
       is unconditional so buses added AFTER this spawn are covered
       too; the PLC re-reads buses.json every ~2 s on its own.
       Discovery (scans) still runs direct/external — only the cyclic
       data path is in-process.  has_raw_nic below only decides the
       runec capability wrapper. */
    let mut has_raw_nic = false;
    if let Ok(text) = std::fs::read_to_string(simdir.join("buses.json")) {
        if let Ok(v) = serde_json::from_str::<serde_json::Value>(&text) {
            if let Some(arr) = v.get("buses").and_then(|b| b.as_array()) {
                for b in arr {
                    let kind = b.get("kind").and_then(|k| k.as_str()).unwrap_or("");
                    let iface = b.get("iface").and_then(|k| k.as_str()).unwrap_or("");
                    if kind == "raw" && !iface.is_empty() {
                        has_raw_nic = true;
                    }
                }
            }
        }
    }
    /* Raw in-process buses need CAP_NET_RAW inside tether-plc.  Wrap
       the bridge in runec when available so its plc child inherits the
       ambient capabilities; without runec the child reports the same
       permission error as before.  udp links need no capabilities. */
    let via_runec = has_raw_nic
        .then(crate::run::ec_privilege_runec)
        .flatten();
    let mut cmd = match via_runec {
        Some(runec) => {
            let mut c = Command::new(runec);
            c.arg(bridge);
            c
        }
        None => Command::new(bridge),
    };
    cmd.arg("--image")
        .arg(image)
        .arg("--map")
        .arg(map_path)
        .arg("--simdir")
        .arg(simdir)
        .arg("--hz")
        .arg("500");
    cmd.arg("--skip-pdo").arg("all");
    cmd.arg("--plc")
        .arg(&plc)
        .arg("--image")
        .arg(image)
        .arg("--package")
        .arg(pkg_file)
        .arg("--ctl")
        .arg(ctl);
    /* --plc consumes every remaining arg as the plc argv — the ec
       args ride along here, --stopped extra stays last.  Passed
       unconditionally: buses.json may not exist yet, but the PLC
       re-reads it every ~2 s, so buses configured after this spawn
       still come up without a runtime restart. */
    cmd.arg("--ec-buses")
        .arg(simdir.join("buses.json"))
        .arg("--ec-map")
        .arg(map_path);
    cmd.args(extra);
    if let Some(d) = cwd {
        cmd.current_dir(d);
    }
    /* own process group: the SIGKILL escalation path signals -pid so
       the plc grandchild can't be orphaned mid-image */
    cmd.process_group(0);
    cmd.spawn().map_err(|e| format!("tether-plc-bridge spawn: {e}"))
}

/// Spawn the supervisor thread.  Called once from `serve()` when
/// `cfg.auto_rt` is set; returns immediately.
pub(crate) fn spawn_supervisor(cfg: &ServeCfg) {
    let cfg = cfg.clone();
    std::thread::spawn(move || {
        /* image name/sizes mirror `tplc dev`: project manifest when a
           project is open, else the "main" defaults (64-byte areas). */
        let proj = cfg.project_root.lock().unwrap().clone();
        let (name, in_sz, out_sz) = proj
            .as_ref()
            .and_then(|r| crate::project::load(r).ok())
            .map(|p| {
                let m = &p.manifest;
                (
                    p.display_name().to_string(),
                    if m.image_in == 0 { 64 } else { m.image_in },
                    if m.image_out == 0 { 64 } else { m.image_out },
                )
            })
            .unwrap_or_else(|| ("main".to_string(), 64, 64));
        let image = crate::run::default_image(&name);
        let cwd = proj.clone();
        let pkg_file =
            std::env::temp_dir().join(format!("tplc-serve-{}.tplc", std::process::id()));
        let tools = cfg.tools.clone();
        eprintln!(
            "tplc serve: auto runtime on {} (image {image})",
            cfg.ctl_sock
        );
        loop {
            if STOP.load(Ordering::Relaxed) {
                break;
            }
            tick(&cfg, &tools, &image, in_sz, out_sz, &cwd, &pkg_file);
            std::thread::sleep(TICK);
        }
    });
}

fn tick(
    cfg: &ServeCfg,
    tools: &Tools,
    image: &str,
    in_sz: u32,
    out_sz: u32,
    cwd: &Option<PathBuf>,
    pkg_file: &Path,
) {
    let now = Instant::now();
    let up = Ctl::probe(&cfg.ctl_sock);
    {
        let mut st = cfg.rt.lock().unwrap();
        if st.stopping {
            return;
        }
        if up {
            /* healthy runtime — reset crash bookkeeping.  The child
               handle stays: try_wait on a live child is cheap and
               reaping here keeps zombie bookkeeping in one place. */
            st.crashes = 0;
            st.down_since = None;
            /* a program start just committed a (possibly new) deploy
               map — restart the runtime child when the map it should
               run differs from what it was spawned with:
               - bridge child + map hash moved → restart bridge
               - plain plc child + deploy now carries a map → upgrade
                 to bridge mode (covers the compile→pkgmap race where
                 the supervisor booted the pre-injection package)
               Logic-only redeploys keep the same map and don't bounce
               the program a second time. */
            if st.map_dirty {
                st.map_dirty = false;
                let want = deployed_map_hash(cfg);
                let drift = if st.child_is_bridge {
                    want != st.spawned_map_hash
                } else {
                    want != 0 && st.child.is_some() && !st.bridge_disabled
                };
                if drift {
                    eprintln!(
                        "tplc serve: deploy map changed — restarting \
                         runtime to apply the new I/O bindings"
                    );
                    /* map_dirty is set by a successful PROG_START — the
                       user just asked the program to run.  The map-driven
                       restart must not silently leave it stopped. */
                    st.run_after_spawn = true;
                    begin_graceful_stop(&mut st);
                }
            }
            return;
        }
        st.down_since.get_or_insert(now);
        reap_child(&mut st, now);
        escalate_term(&mut st, now);
        /* live child but ctl silent past HUNG_AFTER → stop it.  A
           bridge child gets the graceful path (SIGTERM → its own plc
           shutdown → shm release); SIGKILL only via escalate_term. */
        if st.child.is_some()
            && st.term_at.is_none()
            && st.down_since.map(|d| d.elapsed() > HUNG_AFTER).unwrap_or(false)
        {
            if st.child_is_bridge {
                begin_graceful_stop(&mut st);
            } else if let Some(mut c) = st.child.take() {
                let _ = c.kill();
                let _ = c.wait();
                st.crashes += 1;
                st.next_spawn = now + backoff(st.crashes);
            }
        }
        if st.child.is_some() || now < st.next_spawn {
            return;
        }

        /* need a package to boot — the last successful `compile build`
           supplies it (stored by the compile meta-op). */
        let pkg = match boot_pkg(cfg) {
            Some(p) if !p.is_empty() => p,
            _ => return,
        };
        if std::fs::write(pkg_file, &pkg).is_err() {
            return;
        }

        /* package carries a DEPLOY_MAP section → the deploy map must
           actually run: spawn tether-plc-bridge, which owns the image,
           supervises tether-plc, and pumps image↔simdir transports.
           Packages without a map keep the plain tether-plc child. */
        let map_text = if st.bridge_disabled {
            None
        } else {
            deploy_map_text(&pkg)
        };
        if let Some(map_text) = map_text {
            if let Some(bridge) = tools.find("tether-plc-bridge") {
                let map_path = cfg.simdir.join("deploy.map");
                if std::fs::write(&map_path, map_text.as_bytes()).is_ok() {
                    let extra: Vec<String> = boot_extra_args(cfg, st.spawned_once, st.run_after_spawn);
                    match spawn_bridge(
                        tools, &bridge, image, &map_path, &cfg.simdir,
                        pkg_file, &cfg.ctl_sock, &extra, cwd.as_deref(),
                    ) {
                        Ok(c) => {
                            st.spawned_once = true;
                            st.run_after_spawn = false;
                            st.child = Some(c);
                            st.child_is_bridge = true;
                            st.spawned_map_hash = map_hash(&map_text);
                            st.spawned_at = Some(now);
                            /* fresh hung-window: the child gets
                               HUNG_AFTER from NOW to bind its ctl
                               socket, not from whenever the outage
                               began */
                            st.down_since = Some(now);
                            st.next_spawn = now + backoff(0);
                            st.warned_missing = false;
                            return;
                        }
                        Err(e) => {
                            if !st.warned_missing {
                                st.warned_missing = true;
                                eprintln!("tplc serve: auto runtime spawn: {e}");
                            }
                            st.next_spawn = now + backoff(st.crashes + 1);
                            return;
                        }
                    }
                }
            }
        }

        if let Err(e) = crate::run::ensure_image(tools, image, in_sz, out_sz) {
            if !st.warned_missing {
                st.warned_missing = true;
                eprintln!("tplc serve: auto runtime image: {e}");
            }
            return;
        }
        let extra: Vec<String> = boot_extra_args(cfg, st.spawned_once, st.run_after_spawn);
        match crate::run::spawn_rt(tools, image, pkg_file, &cfg.ctl_sock, &extra, cwd.as_deref()) {
            Ok(c) => {
                st.spawned_once = true;
                st.run_after_spawn = false;
                st.child = Some(c);
                st.child_is_bridge = false;
                st.spawned_map_hash = 0;
                st.spawned_at = Some(now);
                /* fresh hung-window: the child gets HUNG_AFTER from NOW to
                   bind its ctl socket, not from whenever the outage began */
                st.down_since = Some(now);
                st.next_spawn = now + backoff(0);
                st.warned_missing = false;
            }
            Err(e) => {
                if !st.warned_missing {
                    st.warned_missing = true;
                    eprintln!("tplc serve: auto runtime spawn: {e}");
                }
                st.next_spawn = now + backoff(st.crashes + 1);
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn map_restart_keeps_the_program_running() {
        /* first boot: bootstrap runtime stays stopped */
        assert_eq!(boot_extra_args_for(false, false, false), vec!["--stopped"]);
        /* auto-built runtime respawn without an explicit deploy: stopped */
        assert_eq!(boot_extra_args_for(true, false, false), vec!["--stopped"]);
        /* explicitly deployed package: run */
        assert!(boot_extra_args_for(true, true, false).is_empty());
        /* PROG_START-triggered map drift: the user asked to run */
        assert!(boot_extra_args_for(true, false, true).is_empty());
        assert!(boot_extra_args_for(false, false, true).is_empty());
    }
}
