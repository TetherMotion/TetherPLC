use super::*;

/* ---------------- compile ---------------- */

/// Binary src frame `[u16 count][u16 nameLen,name,u32 len,content]×N`
/// — the tplccd daemon's wire format.
pub(crate) fn encode_src_frame(files: &[(String, Vec<u8>)]) -> Vec<u8> {
    let total = 2 + files
        .iter()
        .map(|(n, c)| 2 + n.len() + 4 + c.len())
        .sum::<usize>();
    let mut out = Vec::with_capacity(total);
    out.extend_from_slice(&(files.len() as u16).to_le_bytes());
    for (name, content) in files {
        out.extend_from_slice(&(name.len() as u16).to_le_bytes());
        out.extend_from_slice(name.as_bytes());
        out.extend_from_slice(&(content.len() as u32).to_le_bytes());
        out.extend_from_slice(content);
    }
    out
}

/// Compile artifacts kept server-side. The websocket envelope only ever
/// carries the package base64; remote deployment additionally needs the
/// monolithic executable bytes without round-tripping them through the
/// browser.
pub(crate) struct CompileArtifacts {
    pub envelope: serde_json::Value,
    pub monolith: Option<Vec<u8>>,
}

pub(crate) struct CompileOptions<'a> {
    pub build: bool,
    pub time: bool,
    /// Emit out.tplx (with the embedded package mirrored to out.tplc).
    pub monolith: bool,
    /// Explicit DEPLOY_MAP override text. Passing it at compile time is
    /// essential for monoliths: the embedded boot package must carry the
    /// same I/O bindings the later hot-swapped package carries.
    pub deploy_map: Option<&'a str>,
    /// Previous package bytes for online-change/migration analysis.
    pub change_against: Option<&'a [u8]>,
}

impl<'a> CompileOptions<'a> {
    pub fn check() -> Self {
        Self {
            build: false,
            time: false,
            monolith: false,
            deploy_map: None,
            change_against: None,
        }
    }
}

/// Compile `files` via `tplcc check|build --json`; returns the
/// `{compile, exit, package?}` envelope as a JSON value. `check`
/// prefers the tplccd daemon when configured.
pub(crate) fn do_compile(
    cfg: &ServeCfg,
    files: &[(String, Vec<u8>)],
    build: bool,
    time: bool,
) -> serde_json::Value {
    compile_files(
        cfg,
        files,
        &CompileOptions {
            build,
            time,
            ..CompileOptions::check()
        },
    )
    .envelope
}

/// Full compile driver shared by the browser compile meta-op and remote
/// monolith deployment. The daemon fast path applies only to plain checks;
/// builds always run the real driver so cache/package/monolith semantics are
/// exactly tplcc's own.
pub(crate) fn compile_files(
    cfg: &ServeCfg,
    files: &[(String, Vec<u8>)],
    opts: &CompileOptions<'_>,
) -> CompileArtifacts {
    let build = opts.build;
    let time = opts.time;
    if !build && !time {
        if let Some(ds) = &cfg.tplccd {
            if !ds.is_empty() {
                if let Some(mut u) = uds_connect(ds, 500) {
                    let frame = encode_src_frame(files);
                    if u.write_all(&frame).is_ok() {
                        let _ = u.shutdown(std::net::Shutdown::Write);
                        let mut out = Vec::new();
                        let mut b = [0u8; 8192];
                        loop {
                            match u.read(&mut b) {
                                Ok(0) | Err(_) => break,
                                Ok(n) => out.extend_from_slice(&b[..n]),
                            }
                        }
                        if !out.is_empty() {
                            if let Ok(v) = serde_json::from_slice::<serde_json::Value>(&out) {
                                return CompileArtifacts {
                                    envelope: serde_json::json!({"compile": v, "exit": 0}),
                                    monolith: None,
                                };
                            }
                        }
                    }
                }
            }
        }
    }
    let err_env = |msg: &str| {
        serde_json::json!({
            "compile": {"ok": false, "errors": 1, "diags": [
                {"code": "TPLC_E_DRIVER", "severity": "error", "message": msg}]},
            "exit": -1
        })
    };
    if files.is_empty() || files.len() > 64 {
        return CompileArtifacts {
            envelope: err_env("bad src frame"),
            monolith: None,
        };
    }
    let Some(tplcc) = &cfg.tplcc else {
        return CompileArtifacts {
            envelope: err_env("tplcc not found"),
            monolith: None,
        };
    };
    let dir =
        std::env::temp_dir().join(format!("tplc_compile_{}_{}", std::process::id(), unique()));
    if std::fs::create_dir_all(&dir).is_err() {
        return CompileArtifacts {
            envelope: err_env("mkdtemp failed"),
            monolith: None,
        };
    }
    let out_name = if opts.monolith {
        "out.tplx"
    } else {
        "out.tplc"
    };
    let mut args: Vec<String> = if build {
        vec![
            "build".into(),
            "--json".into(),
            "-o".into(),
            out_name.into(),
        ]
    } else {
        vec!["check".into(), "--json".into()]
    };
    if time {
        args.push("--time".into());
    }
    if build {
        if opts.monolith {
            args.push("--monolith".into());
            args.push("--package-out".into());
            args.push("out.tplc".into());
        }
        if let Some(cache) = compile_cache_dir(cfg) {
            args.push("--cache-dir".into());
            args.push(cache.display().to_string());
        }
        if let Some(map) = opts.deploy_map {
            if std::fs::write(dir.join("deploy.map"), map).is_ok() {
                args.push("--deploy-map".into());
                args.push("deploy.map".into());
            }
        }
        if let Some(prev) = opts.change_against {
            if std::fs::write(dir.join("prev.tplc"), prev).is_ok() {
                args.push("--change-against".into());
                args.push("prev.tplc".into());
            }
        }
        /* SourceManifest provenance: when compiling a project, embed
           its complete authoring document (manifest.ui: FBD, ST, HMI
           screens, curves, …) so the package can be compared against
           what generated it. */
        if let Ok(root) = cfg.project_root.lock() {
            if let Some(root) = root.as_ref() {
                let manifest_path = root.join(".tplc").join("project.json");
                if let Ok(text) = std::fs::read(&manifest_path) {
                    if let Ok(v) = serde_json::from_slice::<serde_json::Value>(&text) {
                        let mut meta = v.clone();
                        if let Some(o) = meta.as_object_mut() {
                            o.remove("ui");
                        }
                        let bundle = serde_json::json!({
                            "schema": "tplc.sources.v1",
                            "project": meta,
                            "ui": v.get("ui").cloned(),
                        });
                        if std::fs::write(
                            dir.join("source-bundle.json"),
                            serde_json::to_vec_pretty(&bundle).unwrap_or_default(),
                        )
                        .is_ok()
                        {
                            args.push("--source-bundle".into());
                            args.push("source-bundle.json".into());
                        }
                    }
                }
            }
        }
    }
    /* auto-resolve library refs from the configured libdirs — same
    automagic the WebUI's projectLibRefs does client-side */
    for d in &cfg.libdirs {
        args.push("--libdir".into());
        args.push(d.clone());
    }
    let mut ok = true;
    for (name, content) in files {
        let p = dir.join(name);
        if std::fs::write(&p, content).is_err() {
            ok = false;
            break;
        }
        args.push(name.clone());
    }
    let mut resp = String::new();
    let mut errlog = String::new();
    let mut exit_code: i64 = -1;
    if ok {
        let out = Command::new(tplcc)
            .args(&args)
            .current_dir(&dir)
            .stderr(Stdio::piped())
            .output();
        match out {
            Ok(o) => {
                exit_code = o.status.code().map(|c| c as i64).unwrap_or(-1);
                resp = String::from_utf8_lossy(&o.stdout).into_owned();
                errlog = String::from_utf8_lossy(&o.stderr).into_owned();
            }
            Err(_) => {}
        }
    }
    let mut okv = exit_code == 0;
    if exit_code < 0 && resp.contains("\"ok\":true") {
        okv = true;
        exit_code = 0;
    }
    let compile_json = if !resp.is_empty() && resp.starts_with('{') {
        resp.trim_end().to_string()
    } else {
        /* tplcc died without JSON (panic, missing binary, OOM): surface
        the MEANINGFUL stderr lines — panic message and diagnostics —
        not the whole backtrace, which is useless in the UI */
        let msg = summarize_stderr(&errlog, exit_code);
        format!(
            "{{\"ok\":false,\"errors\":1,\"diags\":[{{\"code\":\"TPLC_E_DRIVER\",\"severity\":\"error\",\"message\":\"{}\"}}]}}",
            json_escape(&msg)
        )
    };
    let mut env = serde_json::json!({});
    if let Ok(cj) = serde_json::from_str::<serde_json::Value>(&compile_json) {
        env["compile"] = cj;
    } else {
        env["compile"] = serde_json::json!({"ok": false, "errors": 1});
    }
    env["exit"] = serde_json::json!(exit_code);
    let mut monolith = None;
    if build && okv {
        let package = std::fs::read(dir.join("out.tplc")).ok();
        if opts.monolith {
            monolith = std::fs::read(dir.join("out.tplx")).ok();
        }
        if let Some(data) = &package {
            env["package"] = serde_json::json!(b64e(data));
            /* keep the bytes for the auto-rt supervisor — it boots
            tether-plc from a file, and this is the only .tplc the
            serve side ever sees (the UI ships them over ctl). */
            if data.len() <= 64 * 1024 * 1024 {
                *cfg.last_pkg.lock().unwrap() = Some(data.clone());
            }
        }
    }
    let _ = std::fs::remove_dir_all(&dir);
    CompileArtifacts {
        envelope: env,
        monolith,
    }
}

/// Persistent compile cache for browser builds. Project sessions keep
/// artifacts in the project; project-less IDE sessions share the normal
/// per-user cache so library packaging still happens once rather than on
/// every keystroke. `tplcc` remains the correctness authority: its key
/// covers compiler identity, resolved sources, libdirs, and packages.
fn compile_cache_dir(cfg: &ServeCfg) -> Option<std::path::PathBuf> {
    if let Ok(root) = cfg.project_root.lock() {
        if let Some(root) = root.as_ref() {
            return Some(root.join(".tplc").join("cache").join("compile"));
        }
    }
    if let Some(d) = std::env::var_os("TPLC_COMPILE_CACHE_DIR") {
        return Some(std::path::PathBuf::from(d));
    }
    if let Some(d) = std::env::var_os("XDG_CACHE_HOME") {
        return Some(std::path::PathBuf::from(d).join("tplc").join("compile"));
    }
    if let Some(d) = std::env::var_os("HOME") {
        return Some(
            std::path::PathBuf::from(d)
                .join(".cache")
                .join("tplc")
                .join("compile"),
        );
    }
    /* No shared /tmp fallback: a predictable cross-user cache directory
    would be poisonable. Without a per-user cache location, browser
    builds simply fall back to uncached correctness. */
    None
}

/// Condense tplcc stderr into one UI-ready message: keeps the panic
/// headline / error lines, drops backtrace boilerplate, caps length.
fn summarize_stderr(errlog: &str, exit_code: i64) -> String {
    if errlog.trim().is_empty() {
        return format!("tplcc exited with code {exit_code} and produced no output");
    }
    let mut keep: Vec<&str> = Vec::new();
    for line in errlog.lines() {
        let t = line.trim();
        if t.is_empty()
            || t.starts_with("note: run with")
            || t.starts_with("stack backtrace")
            || t.starts_with("   ") && t.ends_with("...")
        {
            continue;
        }
        keep.push(t);
        if keep.len() >= 12 {
            break;
        }
    }
    let mut msg = keep.join("\n");
    if msg.len() > 2000 {
        msg.truncate(2000);
        msg.push_str("\n… (truncated)");
    }
    if exit_code != 0 && !msg.contains(&format!("{exit_code}")) {
        msg = format!("exit code {exit_code}:\n{msg}");
    }
    msg
}

/// Remember the package the browser explicitly activated as the running
/// program. Automatic builds keep refreshing `last_pkg`; this separate
/// frozen copy is what crash recovery boots so an undeployed edit never
/// becomes live merely because the runtime restarted.
pub(crate) fn do_deployed_pkg(cfg: &ServeCfg, pkg_b64: &str) -> Result<(), String> {
    let pkg = b64d(pkg_b64);
    if pkg.is_empty() || pkg.len() > 64 * 1024 * 1024 {
        return Err("bad package payload".into());
    }
    tplc_pkg::Package::parse(&pkg).map_err(|e| format!("invalid package: {e}"))?;
    *cfg.deployed_pkg.lock().unwrap() = Some(pkg);
    Ok(())
}

pub(crate) fn unique() -> u64 {
    use std::sync::atomic::{AtomicU64, Ordering};
    static C: AtomicU64 = AtomicU64::new(0);
    C.fetch_add(1, Ordering::Relaxed)
}

/* ---------------- pkgmap ---------------- */

/// Inject a DEPLOY_MAP section into a .tplc package; returns the new
/// package bytes or an error string.
pub(crate) fn do_pkgmap(cfg: &ServeCfg, pkg_b64: &str, map_text: &str) -> Result<Vec<u8>, String> {
    let pkg = b64d(pkg_b64);
    if pkg.is_empty() || pkg.len() > 64 * 1024 * 1024 {
        return Err("bad package payload".into());
    }
    let tplcc = cfg.tplcc.as_ref().ok_or("tplcc not found")?;
    let dir = std::env::temp_dir().join(format!("tplc_pkgmap_{}_{}", std::process::id(), unique()));
    if std::fs::create_dir_all(&dir).is_err() {
        return Err("mkdtemp failed".into());
    }
    let ok = std::fs::write(dir.join("in.tplc"), &pkg).is_ok()
        && std::fs::write(dir.join("map.txt"), map_text.as_bytes()).is_ok();
    if !ok {
        let _ = std::fs::remove_dir_all(&dir);
        return Err("pkgmap temp write failed".into());
    }
    let out = Command::new(tplcc)
        .args([
            "pkg",
            "add-section",
            "in.tplc",
            "--type",
            "0x31",
            "--file",
            "map.txt",
            "-o",
            "out.tplc",
        ])
        .current_dir(&dir)
        .stderr(Stdio::piped())
        .output();
    let mut errlog = String::new();
    if let Ok(o) = out {
        errlog = String::from_utf8_lossy(&o.stderr).into_owned();
        if let Ok(res) = std::fs::read(dir.join("out.tplc")) {
            if !res.is_empty() {
                /* the injected package is what actually gets deployed —
                keep it as the auto-rt boot package too, or a crash
                restart would silently drop the deploy map (I/O
                bindings) until the next manual deploy. */
                if res.len() <= 64 * 1024 * 1024 {
                    *cfg.last_pkg.lock().unwrap() = Some(res.clone());
                }
                let _ = std::fs::remove_dir_all(&dir);
                return Ok(res);
            }
        }
    }
    let _ = std::fs::remove_dir_all(&dir);
    Err(if errlog.is_empty() {
        "tplcc pkg add-section failed".into()
    } else {
        errlog
    })
}
