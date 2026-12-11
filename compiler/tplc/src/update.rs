//! `tplc update` — orchestrated executable replacement for monolithic
//! runtimes. A monolith cannot hot-swap in-process; its update is a
//! process replacement with state handoff:
//!
//!   1. ctl RT_STATUS  -> running process pid
//!   2. /proc/<pid>/{exe,cmdline} -> current binary + launch args
//!   3. rollback copy of the current binary (<exe>.prev)
//!   4. ctl PROG_FREEZE -> state handoff file
//!   5. SIGTERM + wait for exit
//!   6. spawn the new binary with the original args + --resume
//!   7. health window: ctl answers ping and the program runs
//!   8. failure -> kill the new process, respawn the .prev copy with
//!      the same freeze file (state rewinds to the freeze point —
//!      the correct rollback semantics) and report the outcome
//!
//! The state file generation rules the flow relies on:
//!   * freeze is atomic (tmp+rename) — the successor either reads a
//!     complete handoff or none
//!   * resume validates abi/layout/migration chain, so an
//!     incompatible update refuses rather than corrupting state
//!   * resume applies exactly once — a crash-restart of the new
//!     binary does not rewind already-progressed state

use crate::ctl::{op, Ctl};
use std::fs;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::time::{Duration, Instant};

struct LaunchSpec {
    exe: PathBuf,
    args: Vec<String>,
    pid: u32,
}

fn read_status_pid(sock: &str) -> Result<u32, String> {
    let mut c = Ctl::connect(sock, 2000).map_err(|e| format!("connect: {e}"))?;
    c.hello("tplc-update").map_err(|e| format!("hello: {e}"))?;
    let pl = c
        .call_ok(op::RT_STATUS, &[])
        .map_err(|e| format!("rt_status: {e}"))?;
    /* fixed struct: proto_ver..version[64] then ec tail, then pid at
    byte offset 128 (proto v4 tail). Older runtimes reply shorter —
    no pid, no update orchestration. */
    if pl.len() < 132 {
        return Err(format!(
            "rt_status reply too short for pid ({}B) — runtime predates proto v4",
            pl.len()
        ));
    }
    Ok(u32::from_le_bytes([pl[128], pl[129], pl[130], pl[131]]))
}

fn launch_spec(pid: u32) -> Result<LaunchSpec, String> {
    let exe = fs::read_link(format!("/proc/{pid}/exe"))
        .map_err(|e| format!("read /proc/{pid}/exe: {e}"))?;
    let raw = fs::read(format!("/proc/{pid}/cmdline"))
        .map_err(|e| format!("read /proc/{pid}/cmdline: {e}"))?;
    let mut parts: Vec<String> = raw
        .split(|&b| b == 0)
        .filter(|s| !s.is_empty())
        .map(|s| String::from_utf8_lossy(s).into_owned())
        .collect();
    if !parts.is_empty() {
        parts.remove(0); /* argv[0] — the exe path itself */
    }
    Ok(LaunchSpec {
        exe,
        args: parts,
        pid,
    })
}

fn arg_value(args: &[String], key: &str) -> Option<String> {
    let mut it = args.iter();
    while let Some(a) = it.next() {
        if a == key {
            return it.next().cloned();
        }
    }
    None
}

/* rebuild the launch args for the successor: drop any previous
--resume/--resume-required (the handoff is consumed exactly once —
re-resuming would rewind), then append this update's --resume. */
fn successor_args(args: &[String], freeze: &str, strict: bool) -> Vec<String> {
    let mut out = Vec::new();
    let mut it = args.iter().peekable();
    while let Some(a) = it.next() {
        if a == "--resume" || a == "--resume-required" {
            it.next(); /* swallow the value */
            continue;
        }
        out.push(a.clone());
    }
    out.push(if strict {
        "--resume-required".into()
    } else {
        "--resume".into()
    });
    out.push(freeze.into());
    out
}

fn wait_pid_exit(pid: u32, timeout: Duration) -> bool {
    let dl = Instant::now() + timeout;
    while Instant::now() < dl {
        if !Path::new(&format!("/proc/{pid}")).exists() {
            return true;
        }
        std::thread::sleep(Duration::from_millis(50));
    }
    false
}

fn spawn_detached(exe: &Path, args: &[String]) -> Result<u32, String> {
    let child = Command::new(exe)
        .args(args)
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .spawn()
        .map_err(|e| format!("spawn {}: {e}", exe.display()))?;
    Ok(child.id())
}

fn health_ok(sock: &str, window: Duration) -> bool {
    let dl = Instant::now() + window;
    while Instant::now() < dl {
        if let Ok(mut c) = Ctl::connect(sock, 500) {
            if c.hello("tplc-update").is_ok() && c.call_ok(op::PING, &[]).is_ok() {
                return true;
            }
        }
        std::thread::sleep(Duration::from_millis(100));
    }
    false
}

fn kill_pid(pid: u32) {
    unsafe { libc::kill(pid as i32, libc::SIGTERM) };
}

pub fn cmd_update(args: &[String]) -> i32 {
    let mut sock: Option<String> = None;
    let mut new_tplx: Option<String> = None;
    let mut health_ms: u64 = 10000;
    let mut freeze_override: Option<String> = None;
    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--ctl" | "--socket" | "-s" => {
                i += 1;
                sock = args.get(i).cloned();
            }
            "--health-timeout-ms" => {
                i += 1;
                health_ms = args.get(i).and_then(|v| v.parse().ok()).unwrap_or(10000);
            }
            "--freeze" => {
                i += 1;
                freeze_override = args.get(i).cloned();
            }
            a if !a.starts_with('-') && new_tplx.is_none() => {
                new_tplx = Some(a.into());
            }
            other => {
                eprintln!("tplc update: unknown argument `{other}`");
                return 2;
            }
        }
        i += 1;
    }
    let (Some(new_tplx), Some(sock)) = (new_tplx, sock) else {
        eprintln!(
            "usage: tplc update <new.tplx> --ctl <sock> [--freeze path] [--health-timeout-ms N]"
        );
        return 2;
    };
    if !Path::new(&new_tplx).exists() {
        eprintln!("tplc update: {new_tplx} does not exist");
        return 2;
    }

    /* 1-2: identity + launch spec of the running process */
    let pid = match read_status_pid(&sock) {
        Ok(p) => p,
        Err(e) => {
            eprintln!("tplc update: {e}");
            return 1;
        }
    };
    let spec = match launch_spec(pid) {
        Ok(s) => s,
        Err(e) => {
            eprintln!("tplc update: {e}");
            return 1;
        }
    };
    println!("update: running pid {} ({})", spec.pid, spec.exe.display());

    /* freeze path: explicit > the deployment's own --freeze arg */
    let freeze = freeze_override
        .or_else(|| arg_value(&spec.args, "--freeze"))
        .unwrap_or_else(|| format!("{}.freeze", spec.exe.display()));
    let strict = arg_value(&spec.args, "--resume-required").is_some();

    /* 3: rollback copy — single generation, overwritten per update */
    let prev = PathBuf::from(format!("{}.prev", spec.exe.display()));
    if let Err(e) = fs::copy(&spec.exe, &prev) {
        eprintln!("tplc update: rollback copy {}: {e}", prev.display());
        return 1;
    }

    /* 4: freeze the live state */
    let freeze_result = (|| -> Result<(), String> {
        let mut c = Ctl::connect(&sock, 3000).map_err(|e| format!("connect: {e}"))?;
        c.hello("tplc-update").map_err(|e| format!("hello: {e}"))?;
        let pb = freeze.as_bytes();
        let mut payload = (pb.len() as u16).to_le_bytes().to_vec();
        payload.extend_from_slice(pb);
        c.call_ok(op::PROG_FREEZE, &payload)
            .map_err(|e| format!("freeze: {e}"))?;
        Ok(())
    })();
    if let Err(e) = freeze_result {
        eprintln!("tplc update: {e}");
        return 1;
    }
    println!("update: state frozen → {freeze}");

    /* 5: stop the predecessor */
    kill_pid(spec.pid);
    if !wait_pid_exit(spec.pid, Duration::from_secs(10)) {
        eprintln!("tplc update: pid {} did not exit in 10 s — aborting (no state lost: the old binary is still up)", spec.pid);
        return 1;
    }
    println!("update: predecessor exited");

    /* 6-7: successor spawn + health window */
    let args = successor_args(&spec.args, &freeze, strict);
    let health = Duration::from_millis(health_ms);
    let new_pid = match spawn_detached(Path::new(&new_tplx), &args) {
        Ok(p) => p,
        Err(e) => {
            eprintln!("tplc update: {e} — rolling back");
            rollback(&prev, &args, &sock, health);
            return 1;
        }
    };
    if health_ok(&sock, health) {
        println!(
            "update: SUCCESS — {} now serving pid {} (rollback copy at {})",
            new_tplx,
            new_pid,
            prev.display()
        );
        return 0;
    }

    /* 8: rollback */
    eprintln!(
        "tplc update: no healthy ctl within {} ms — rolling back",
        health_ms
    );
    kill_pid(new_pid);
    wait_pid_exit(new_pid, Duration::from_secs(5));
    rollback(&prev, &args, &sock, health)
}

fn rollback(prev: &Path, args: &[String], sock: &str, health: Duration) -> i32 {
    match spawn_detached(prev, args) {
        Ok(p) => {
            if health_ok(sock, health) {
                eprintln!(
                    "update: rollback RESTORED — {} running as pid {} (state rewound to the freeze point)",
                    prev.display(), p
                );
                1 /* the update still failed — nonzero either way */
            } else {
                eprintln!(
                    "update: rollback UNHEALTHY — {} spawned as pid {} but no ctl answer; manual intervention",
                    prev.display(), p
                );
                1
            }
        }
        Err(e) => {
            eprintln!("update: rollback spawn failed: {e} — manual intervention");
            1
        }
    }
}
