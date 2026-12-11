//! Content-addressed final-executable cache for monolithic builds.
//!
//! The key is the semantic package-compile key plus the runtime-core
//! linkset identity. Entries store both the executable and its embedded
//! package sidecar so `--package-out` remains reproducible on a hit.

use sha2::{Digest, Sha256};
use std::path::{Path, PathBuf};

fn hex(digest: sha2::digest::Output<Sha256>) -> String {
    digest.iter().map(|b| format!("{b:02x}")).collect()
}

pub(crate) fn key(semantic_compile_key: &str, runtime_core_fingerprint: &str) -> String {
    let mut h = Sha256::new();
    h.update(b"tplc-monolith-cache-v1\0");
    h.update(semantic_compile_key.as_bytes());
    h.update([0]);
    h.update(runtime_core_fingerprint.as_bytes());
    h.update([0]);
    hex(h.finalize())
}

fn exe_path(root: &Path, key: &str) -> PathBuf {
    root.join("monolith").join(format!("{key}.tplx"))
}

fn pkg_path(root: &Path, key: &str) -> PathBuf {
    root.join("monolith").join(format!("{key}.tplc"))
}

fn valid_exe(path: &Path) -> bool {
    match std::fs::read(path) {
        Ok(b) => b.len() > 4 && b[..4] == [0x7f, b'E', b'L', b'F'],
        Err(_) => false,
    }
}

fn atomic_link_or_copy(src: &Path, dst: &Path) -> Result<(), String> {
    let parent = dst.parent().unwrap_or_else(|| Path::new("."));
    std::fs::create_dir_all(parent).map_err(|e| format!("mkdir {}: {e}", parent.display()))?;
    let nanos = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.subsec_nanos())
        .unwrap_or(0);
    let file = dst
        .file_name()
        .and_then(|n| n.to_str())
        .unwrap_or("artifact");
    let tmp = parent.join(format!(".{file}.tmp-{}-{nanos}", std::process::id()));
    if std::fs::hard_link(src, &tmp).is_err() {
        std::fs::copy(src, &tmp)
            .map_err(|e| format!("copy {} → {}: {e}", src.display(), tmp.display()))?;
    }
    match std::fs::rename(&tmp, dst) {
        Ok(()) => Ok(()),
        Err(e) => {
            let _ = std::fs::remove_file(&tmp);
            Err(format!("publish {}: {e}", dst.display()))
        }
    }
}

pub(crate) fn lookup(
    root: &Path,
    key: &str,
    out: &Path,
    package_out: Option<&Path>,
) -> Result<bool, String> {
    let exe = exe_path(root, key);
    if !exe.is_file() || !valid_exe(&exe) {
        return Ok(false);
    }
    if package_out.is_some() && !pkg_path(root, key).is_file() {
        return Ok(false);
    }
    atomic_link_or_copy(&exe, out)?;
    if let Some(pp) = package_out {
        atomic_link_or_copy(&pkg_path(root, key), pp)?;
    }
    Ok(true)
}

fn prune(root: &Path) {
    let max_bytes = std::env::var("TPLC_MONOLITH_CACHE_MAX_BYTES")
        .ok()
        .and_then(|v| v.parse::<u64>().ok())
        .unwrap_or(1024 * 1024 * 1024);
    if max_bytes == 0 {
        return;
    }
    let dir = root.join("monolith");
    let mut files: Vec<(u128, u64, PathBuf)> = Vec::new();
    if let Ok(rd) = std::fs::read_dir(&dir) {
        for e in rd.flatten() {
            let path = e.path();
            if !path.is_file() {
                continue;
            }
            if let Ok(meta) = e.metadata() {
                let stamp = meta
                    .modified()
                    .ok()
                    .and_then(|t| t.duration_since(std::time::UNIX_EPOCH).ok())
                    .map(|d| d.as_nanos())
                    .unwrap_or(0);
                files.push((stamp, meta.len(), path));
            }
        }
    }
    let mut total: u64 = files.iter().map(|(_, n, _)| *n).sum();
    if total <= max_bytes {
        return;
    }
    files.sort_by_key(|(stamp, _, _)| *stamp);
    for (_, len, path) in files {
        if total <= max_bytes {
            break;
        }
        if std::fs::remove_file(&path).is_ok() {
            total = total.saturating_sub(len);
        }
    }
}

pub(crate) fn store(root: &Path, key: &str, built: &Path, pkg: &[u8]) -> Result<(), String> {
    if !valid_exe(built) {
        return Err(format!(
            "not caching invalid executable {}",
            built.display()
        ));
    }
    let exe = exe_path(root, key);
    if !exe.is_file() {
        atomic_link_or_copy(built, &exe)?;
    }
    let pp = pkg_path(root, key);
    if !pp.is_file() {
        let parent = pp.parent().unwrap_or_else(|| Path::new("."));
        std::fs::create_dir_all(parent).map_err(|e| format!("mkdir {}: {e}", parent.display()))?;
        let tmp = parent.join(format!(".pkg.tmp-{}", std::process::id()));
        std::fs::write(&tmp, pkg).map_err(|e| format!("write {}: {e}", tmp.display()))?;
        std::fs::rename(&tmp, &pp).map_err(|e| format!("publish {}: {e}", pp.display()))?;
    }
    prune(root);
    Ok(())
}
