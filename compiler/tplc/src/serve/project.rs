use super::*;

/* ---------------- project & git meta-ops ----------------
WS ops (JSON {"id":N,"op":"…"} → {"id":N,"ok":bool,"data"|"error"}):
  project_get / projects / project_open / project_save
  project_files / project_file_get / project_file_put / project_file_delete
  git_status / git_log / git_diff / git_branch / git_commit
The active project root lives in cfg.project_root (Arc<Mutex>) so
project_open re-roots every connection. */

pub(crate) fn proj_root(cfg: &ServeCfg) -> Option<PathBuf> {
    cfg.project_root.lock().ok().and_then(|g| g.clone())
}

pub(crate) fn pj_err(m: &str) -> serde_json::Value {
    serde_json::json!({"ok": false, "error": m})
}

pub(crate) fn pj_ok(v: serde_json::Value) -> serde_json::Value {
    serde_json::json!({"ok": true, "data": v})
}

pub(crate) fn project_manifest_json(p: &crate::project::Project) -> serde_json::Value {
    serde_json::json!({
        "root": p.root.display().to_string(),
        "name": p.display_name(),
        "manifest": p.manifest,
        "git": crate::git::is_repo(&p.root),
        "branch": crate::git::branch(&p.root).unwrap_or_default(),
    })
}

/// Dispatch for ops starting with `project`/`git_`/`projects`.
/// Returns Some(reply) for handled ops, None for unknown.
pub(crate) fn project_meta(
    cfg: &ServeCfg,
    op: &str,
    req: &serde_json::Value,
) -> Option<serde_json::Value> {
    let s = |k: &str| req.get(k).and_then(|v| v.as_str()).unwrap_or("");
    match op {
        "project_get" => {
            let Some(root) = proj_root(cfg) else {
                return Some(pj_err("no project open"));
            };
            return Some(match crate::project::load(&root) {
                Ok(p) => pj_ok(project_manifest_json(&p)),
                Err(e) => pj_err(&e),
            });
        }
        "projects" => {
            let list: Vec<String> = crate::project::recent()
                .iter()
                .map(|p| p.display().to_string())
                .collect();
            return Some(pj_ok(serde_json::json!(list)));
        }
        "project_open" => {
            let path = s("path");
            if path.is_empty() {
                return Some(pj_err(
                    "missing path — pass {\"op\":\"project_open\",\"path\":\"<dir>\"}",
                ));
            }
            let dir = PathBuf::from(path);
            if !dir.exists() {
                return Some(pj_err(&format!(
                    "project directory not found: {path} — use project_new to create it"
                )));
            }
            if !dir.is_dir() {
                return Some(pj_err(&format!("not a directory: {path}")));
            }
            let proj = match crate::project::discover(&dir) {
                Some(root) => crate::project::load(&root),
                None => crate::project::init(&dir, None),
            };
            return Some(match proj {
                Ok(p) => {
                    if let Ok(mut g) = cfg.project_root.lock() {
                        *g = Some(p.root.clone());
                    }
                    crate::project::record_recent(&p.root);
                    pj_ok(project_manifest_json(&p))
                }
                Err(e) => pj_err(&format!("cannot open project {path}: {e}")),
            });
        }
        "project_new" => {
            let path = s("path");
            if path.is_empty() {
                return Some(pj_err(
                    "missing path — pass {\"op\":\"project_new\",\"path\":\"<dir>\"}",
                ));
            }
            let name = s("name");
            // init() creates the directory, scaffolds src/main.st,
            // writes .tplc/project.json + .gitignore and git-inits.
            return Some(
                match crate::project::init(
                    &PathBuf::from(path),
                    if name.is_empty() { None } else { Some(name) },
                ) {
                    Ok(p) => {
                        if let Ok(mut g) = cfg.project_root.lock() {
                            *g = Some(p.root.clone());
                        }
                        pj_ok(project_manifest_json(&p))
                    }
                    Err(e) => pj_err(&format!("cannot create project {path}: {e}")),
                },
            );
        }
        "project_save" => {
            let Some(root) = proj_root(cfg) else {
                return Some(pj_err("no project open"));
            };
            // body is a full manifest; unknown keys round-trip via
            // `extra`.  Strip the envelope keys (id/op) first; accept
            // either {"manifest": {...}} or flat manifest fields.
            let mut clean = req.clone();
            if let Some(obj) = clean.as_object_mut() {
                obj.remove("id");
                obj.remove("op");
            }
            let parsed = match clean.get("manifest") {
                Some(inner) => serde_json::from_value::<crate::project::Manifest>(inner.clone()),
                None => serde_json::from_value::<crate::project::Manifest>(clean),
            };
            let manifest = match parsed {
                Ok(m) => m,
                Err(e) => return Some(pj_err(&format!("bad manifest: {e}"))),
            };
            let p = crate::project::Project {
                root: root.clone(),
                manifest,
            };
            return Some(match p.save() {
                Ok(()) => pj_ok(serde_json::json!({"saved": true})),
                Err(e) => pj_err(&format!("save {}: {e}", p.manifest_path().display())),
            });
        }
        "project_files" => {
            let Some(root) = proj_root(cfg) else {
                return Some(pj_err("no project open"));
            };
            #[derive(serde::Serialize)]
            struct FEntry {
                path: String,
                size: u64,
            }
            let mut out: Vec<FEntry> = Vec::new();
            let mut stack = vec![root.clone()];
            while let Some(d) = stack.pop() {
                if out.len() >= 5000 {
                    break;
                }
                let Ok(rd) = std::fs::read_dir(&d) else {
                    continue;
                };
                for e in rd.flatten() {
                    let p = e.path();
                    let name = e.file_name().to_string_lossy().to_string();
                    if p.is_dir() {
                        if name == ".git" || name == "build" {
                            continue;
                        }
                        stack.push(p);
                    } else if p.is_file() {
                        let rel = p
                            .strip_prefix(&root)
                            .map(|r| r.display().to_string())
                            .unwrap_or_default();
                        out.push(FEntry {
                            path: rel,
                            size: e.metadata().map(|m| m.len()).unwrap_or(0),
                        });
                    }
                }
            }
            out.sort_by(|a, b| a.path.cmp(&b.path));
            return Some(pj_ok(serde_json::json!(out)));
        }
        "project_file_get" | "project_file_put" | "project_file_delete" => {
            let Some(root) = proj_root(cfg) else {
                return Some(pj_err("no project open"));
            };
            let rel = s("path");
            let Some(abs) = crate::project::safe_join(&root, &rel) else {
                return Some(pj_err(&format!("bad path: {rel}")));
            };
            return Some(match op {
                "project_file_get" => match std::fs::metadata(&abs) {
                    Ok(m) if m.is_file() => {
                        if m.len() > 4 * 1024 * 1024 {
                            pj_err(&format!("file > 4 MiB: {rel}"))
                        } else {
                            match std::fs::read(&abs) {
                                Ok(data) => pj_ok(serde_json::json!({
                                    "path": rel,
                                    "content": String::from_utf8_lossy(&data),
                                    "size": m.len(),
                                })),
                                Err(e) => pj_err(&format!("read {}: {e}", abs.display())),
                            }
                        }
                    }
                    _ => pj_err(&format!("no such file: {rel}")),
                },
                "project_file_put" => {
                    let content = s("content").to_string();
                    if let Some(d) = abs.parent() {
                        if let Err(e) = std::fs::create_dir_all(d) {
                            return Some(pj_err(&format!("mkdir {}: {e}", d.display())));
                        }
                    }
                    match std::fs::write(&abs, &content) {
                        Ok(()) => pj_ok(serde_json::json!({"written": rel})),
                        Err(e) => pj_err(&format!("write {}: {e}", abs.display())),
                    }
                }
                _ => match std::fs::remove_file(&abs) {
                    Ok(()) => pj_ok(serde_json::json!({"deleted": rel})),
                    Err(e) => pj_err(&format!("delete {}: {e}", abs.display())),
                },
            });
        }
        "git_status" | "git_log" | "git_diff" | "git_branch" | "git_commit" => {
            let Some(root) = proj_root(cfg) else {
                return Some(pj_err("no project open"));
            };
            return Some(match op {
                "git_status" => match crate::git::status(&root) {
                    Ok(entries) => pj_ok(serde_json::json!(entries)),
                    Err(e) => pj_err(&e),
                },
                "git_log" => {
                    let n = req.get("n").and_then(|v| v.as_u64()).unwrap_or(50) as usize;
                    match crate::git::log(&root, n) {
                        Ok(commits) => pj_ok(serde_json::json!(commits)),
                        Err(e) => pj_err(&e),
                    }
                }
                "git_diff" => {
                    let p = req.get("path").and_then(|v| v.as_str());
                    match crate::git::diff(&root, p) {
                        Ok(Some(d)) => {
                            let d = if d.len() > 512 * 1024 {
                                format!("{}\n… [truncated]", &d[..512 * 1024])
                            } else {
                                d
                            };
                            pj_ok(serde_json::json!({"diff": d}))
                        }
                        Ok(None) => pj_ok(serde_json::json!({"diff": null})),
                        Err(e) => pj_err(&e),
                    }
                }
                "git_branch" => match crate::git::branch(&root) {
                    Ok(b) => pj_ok(serde_json::json!({"branch": b})),
                    Err(e) => pj_err(&e),
                },
                _ => {
                    let msg = s("message");
                    if msg.trim().is_empty() {
                        pj_err("empty commit message")
                    } else {
                        match crate::git::commit(&root, msg) {
                            Ok(oid) => pj_ok(serde_json::json!({
                                "oid": oid,
                                "short": &oid[..7.min(oid.len())],
                            })),
                            Err(e) => pj_err(&e),
                        }
                    }
                }
            });
        }
        _ => return None,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::serve::{unique, BusManager, RemoteManager, RtSup, ServeCfg};
    use crate::tools::Tools;

    fn test_cfg(root: Option<PathBuf>) -> ServeCfg {
        ServeCfg {
            project_root: Arc::new(Mutex::new(root)),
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
            simdir: std::env::temp_dir(),
            buses: Arc::new(Mutex::new(BusManager::default())),
            auto_rt: false,
            last_pkg: Arc::new(Mutex::new(None)),
            deployed_pkg: Arc::new(Mutex::new(None)),
            rt: Arc::new(Mutex::new(RtSup::default())),
            remote: Arc::new(Mutex::new(RemoteManager::default())),
            remote_ops: Arc::new(Mutex::new(())),
        }
    }

    fn tmpdir(tag: &str) -> PathBuf {
        std::env::temp_dir().join(format!(
            "tplc-serve-proj-{}-{}-{}",
            std::process::id(),
            tag,
            unique()
        ))
    }

    #[test]
    fn project_ops_without_project_report_no_project_open() {
        let cfg = test_cfg(None);
        for op in [
            "project_get",
            "project_save",
            "project_files",
            "project_file_get",
            "git_status",
        ] {
            let v = project_meta(&cfg, op, &serde_json::json!({})).unwrap();
            assert_eq!(v["ok"], false, "{op}");
            assert_eq!(v["error"], "no project open", "{op}");
        }
    }

    #[test]
    fn project_open_missing_dir_names_path_and_hint() {
        let cfg = test_cfg(None);
        let missing = tmpdir("missing");
        let v = project_meta(
            &cfg,
            "project_open",
            &serde_json::json!({"path": missing.display().to_string()}),
        )
        .unwrap();
        assert_eq!(v["ok"], false);
        let err = v["error"].as_str().unwrap();
        assert!(err.contains(&missing.display().to_string()), "{err}");
        assert!(err.contains("project_new"), "{err}");
    }

    #[test]
    fn project_open_file_path_reports_not_a_directory() {
        let cfg = test_cfg(None);
        let f = tmpdir("file");
        std::fs::create_dir_all(f.parent().unwrap()).unwrap();
        std::fs::write(&f, b"x").unwrap();
        let v = project_meta(
            &cfg,
            "project_open",
            &serde_json::json!({"path": f.display().to_string()}),
        )
        .unwrap();
        assert_eq!(v["ok"], false);
        let err = v["error"].as_str().unwrap();
        assert!(err.contains("not a directory"), "{err}");
        assert!(err.contains(&f.display().to_string()), "{err}");
        let _ = std::fs::remove_file(&f);
    }

    #[test]
    fn project_open_then_get_roundtrip() {
        let cfg = test_cfg(None);
        let dir = tmpdir("open");
        std::fs::create_dir_all(&dir).unwrap();
        let v = project_meta(
            &cfg,
            "project_open",
            &serde_json::json!({"path": dir.display().to_string()}),
        )
        .unwrap();
        assert_eq!(v["ok"], true, "{}", v["error"]);
        let v = project_meta(&cfg, "project_get", &serde_json::json!({})).unwrap();
        assert_eq!(v["ok"], true, "{}", v["error"]);
        assert_eq!(v["data"]["root"], dir.canonicalize().unwrap().display().to_string());
        let _ = std::fs::remove_dir_all(&dir);
    }
}
