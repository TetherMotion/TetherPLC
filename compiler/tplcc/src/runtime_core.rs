//! Versioned C++/Tether runtime-core link manifest used by monolithic builds.
//!
//! The runtime core is produced out-of-band by the CMake/runtime build.  PLC
//! compilation only consumes its object/archive list, keeping Tether's heavy
//! C++ compilation out of the per-project compile path.

use sha2::{Digest, Sha256};
use std::path::{Path, PathBuf};

#[derive(Debug)]
pub(crate) struct RuntimeCore {
    pub linker: String,
    pub args: Vec<String>,
    pub build_dir: Option<String>,
    pub tether_static_dir: Option<String>,
    pub inputs_sha256: Option<String>,
}

impl RuntimeCore {
    pub fn fingerprint(&self) -> String {
        let mut h = Sha256::new();
        h.update(b"tplc.runtime-core.link.v1\0");
        h.update(self.linker.as_bytes());
        h.update([0]);
        if let Some(fp) = &self.inputs_sha256 {
            h.update(fp.as_bytes());
        }
        h.update([0]);
        for a in &self.args {
            h.update(a.as_bytes());
            h.update([0]);
        }
        h.finalize().iter().map(|b| format!("{b:02x}")).collect()
    }
}

fn manifest_path(path: &Path) -> PathBuf {
    if path.is_dir() {
        path.join("manifest.json")
    } else {
        path.to_path_buf()
    }
}

fn repo_build_manifest() -> Option<PathBuf> {
    let exe = std::env::current_exe().ok()?;
    // <repo>/compiler/target/{debug,release}/tplcc → <repo>
    let repo = exe.parent()?.parent()?.parent()?.parent()?;
    Some(
        repo.join("build")
            .join("runtime-core")
            .join("manifest.json"),
    )
}

pub(crate) fn default_manifest_candidates() -> Vec<PathBuf> {
    let mut out = Vec::new();
    if let Some(p) = repo_build_manifest() {
        out.push(p);
    }
    out.push(PathBuf::from("build/runtime-core/manifest.json"));
    out.push(PathBuf::from("/usr/lib/tplc/runtime-core/manifest.json"));
    out
}

pub(crate) fn load(explicit: Option<&str>) -> Result<(RuntimeCore, PathBuf), String> {
    let mut candidates = Vec::new();
    if let Some(p) = explicit {
        candidates.push(PathBuf::from(p));
    } else if let Some(p) = std::env::var_os("TPLC_RUNTIME_CORE") {
        candidates.push(PathBuf::from(p));
    } else {
        candidates.extend(default_manifest_candidates());
    }

    let mut tried = Vec::new();
    for c in candidates {
        let mp = manifest_path(&c);
        tried.push(mp.display().to_string());
        if !mp.is_file() {
            continue;
        }
        let text =
            std::fs::read_to_string(&mp).map_err(|e| format!("read {}: {e}", mp.display()))?;
        let value: serde_json::Value =
            serde_json::from_str(&text).map_err(|e| format!("parse {}: {e}", mp.display()))?;
        let linker = value
            .get("linker")
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        let args = value
            .get("args")
            .and_then(|v| v.as_array())
            .map(|a| {
                a.iter()
                    .filter_map(|v| v.as_str().map(str::to_string))
                    .collect::<Vec<_>>()
            })
            .unwrap_or_default();
        let core = RuntimeCore {
            linker,
            args,
            build_dir: value
                .get("build_dir")
                .and_then(|v| v.as_str())
                .map(str::to_string),
            tether_static_dir: value
                .get("tether_static_dir")
                .and_then(|v| v.as_str())
                .map(str::to_string),
            inputs_sha256: value
                .get("inputs_sha256")
                .and_then(|v| v.as_str())
                .map(str::to_string),
        };
        if core.linker.is_empty() || core.args.is_empty() {
            return Err(format!(
                "{}: incomplete runtime-core manifest",
                mp.display()
            ));
        }
        return Ok((core, mp));
    }
    Err(format!(
        "no runtime-core manifest found (tried: {}). Build it with `cmake --build build --target tether-plc` followed by `python3 tools/make_runtime_core.py`, or set TPLC_RUNTIME_CORE/--runtime-core",
        tried.join(", ")
    ))
}
