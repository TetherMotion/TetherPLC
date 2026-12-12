//! Content-addressed package cache for compile-if-needed workflows.
//!
//! The cache is deliberately opt-in for bare `tplcc build` (`--cache-dir`
//! or TPLC_COMPILE_CACHE_DIR); umbrella commands such as `tplc run` pass
//! a project cache directory explicitly. A key covers the effective
//! post-resolution sources plus every semantic compiler input. Output
//! paths and diagnostic formatting are intentionally excluded.

use sha2::{Digest, Sha256};
use std::path::{Path, PathBuf};

pub(crate) struct KeyInputs<'a> {
    pub sources: &'a [(String, String)],
    pub lib_pkgs: &'a [String],
    pub libdirs: &'a [String],
    pub target: &'a str,
    pub task_period_ns: u64,
    pub prog_version: &'a str,
    pub checked_arith: bool,
    pub pic_blob: bool,
    pub library_mode: bool,
    pub lib_name: Option<&'a str>,
    pub renames: &'a [(String, String)],
    pub change_against: Option<&'a Path>,
    /// Explicit DEPLOY_MAP override file. Without this the map is
    /// generated from the hashed sources, so None needs no extra input.
    pub deploy_map: Option<&'a Path>,
    /// Authoring-source provenance bundle. It does not affect codegen,
    /// but it is embedded in the package — the cached artifact must not
    /// carry a stale document when only screens/FBD metadata changed.
    pub source_bundle: Option<&'a Path>,
    pub allow_retain_loss: bool,
}

fn hex32(digest: sha2::digest::Output<Sha256>) -> String {
    let mut out = String::with_capacity(64);
    for b in digest {
        out.push_str(&format!("{b:02x}"));
    }
    out
}

fn part(h: &mut Sha256, bytes: &[u8]) {
    h.update((bytes.len() as u64).to_le_bytes());
    h.update(bytes);
}

fn part_str(h: &mut Sha256, s: &str) {
    part(h, s.as_bytes());
}

fn part_bool(h: &mut Sha256, v: bool) {
    h.update([v as u8]);
}

fn part_file(h: &mut Sha256, path: &Path) -> Result<(), String> {
    let bytes =
        std::fs::read(path).map_err(|e| format!("cache key read {}: {e}", path.display()))?;
    part_str(h, &path.display().to_string());
    part(h, &bytes);
    Ok(())
}

fn compiler_identity(h: &mut Sha256) {
    part_str(h, env!("CARGO_PKG_VERSION"));
    if let Ok(exe) = std::env::current_exe() {
        part_str(h, &exe.display().to_string());
        if let Ok(meta) = std::fs::metadata(&exe) {
            h.update(meta.len().to_le_bytes());
            let stamp = meta
                .modified()
                .ok()
                .and_then(|t| t.duration_since(std::time::UNIX_EPOCH).ok())
                .map(|d| d.as_nanos())
                .unwrap_or(0);
            h.update(stamp.to_le_bytes());
        }
    }
}

/// Hash every input that can change the emitted package. Source order is
/// part of the key even when the language is nominally unordered: it is
/// user-visible in ST_SOURCES and diagnostics, and conservative keys are
/// cheaper than correctness bugs.
pub(crate) fn fingerprint(inputs: &KeyInputs<'_>) -> Result<String, String> {
    let mut h = Sha256::new();
    h.update(b"tplc-compile-cache-v1\0");
    compiler_identity(&mut h);
    /* TPLC_RT_LIB substitutes arbitrary object code for the embedded
    runtime archive. Hash the archive bytes rather than trusting a
    path; without this the package cache would route around the
    override entirely. */
    if let Some(rt) = std::env::var_os("TPLC_RT_LIB") {
        let rt = PathBuf::from(rt);
        part_str(&mut h, &rt.display().to_string());
        match std::fs::read(&rt) {
            Ok(bytes) => part(&mut h, &bytes),
            Err(e) => part_str(&mut h, &format!("<unreadable:{e}>")),
        }
    } else {
        h.update([0xff]);
    }
    part_str(&mut h, inputs.target);
    h.update(inputs.task_period_ns.to_le_bytes());
    part_str(&mut h, inputs.prog_version);
    part_bool(&mut h, inputs.checked_arith);
    part_bool(&mut h, inputs.pic_blob);
    part_bool(&mut h, inputs.library_mode);
    part_bool(&mut h, inputs.allow_retain_loss);
    part_str(&mut h, inputs.lib_name.unwrap_or(""));
    for d in inputs.libdirs {
        part_str(&mut h, d);
    }
    for p in inputs.lib_pkgs {
        part_file(&mut h, Path::new(p))?;
    }
    for (old, new) in inputs.renames {
        part_str(&mut h, old);
        part_str(&mut h, new);
    }
    if let Some(p) = inputs.change_against {
        part_file(&mut h, p)?;
    } else {
        h.update([0xff]);
    }
    if let Some(p) = inputs.deploy_map {
        part_file(&mut h, p)?;
    } else {
        h.update([0xfe]);
    }
    if let Some(p) = inputs.source_bundle {
        part_file(&mut h, p)?;
    } else {
        h.update([0xfd]);
    }
    for (name, text) in inputs.sources {
        part_str(&mut h, name);
        part_str(&mut h, text);
    }
    Ok(hex32(h.finalize()))
}

fn package_valid(path: &Path) -> bool {
    match std::fs::read(path) {
        Ok(bytes) => tplc_pkg::reader::Package::parse(&bytes).is_ok(),
        Err(_) => false,
    }
}

fn atomic_copy(src: &Path, dst: &Path) -> Result<(), String> {
    let parent = dst.parent().unwrap_or_else(|| Path::new("."));
    std::fs::create_dir_all(parent).map_err(|e| format!("mkdir {}: {e}", parent.display()))?;
    let nanos = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.subsec_nanos())
        .unwrap_or(0);
    let file = dst
        .file_name()
        .and_then(|n| n.to_str())
        .unwrap_or("package.tplc");
    let tmp = parent.join(format!(".{file}.tmp-{}-{nanos}", std::process::id()));
    std::fs::copy(src, &tmp)
        .map_err(|e| format!("copy {} → {}: {e}", src.display(), tmp.display()))?;
    match std::fs::rename(&tmp, dst) {
        Ok(()) => Ok(()),
        Err(e) => {
            let _ = std::fs::remove_file(&tmp);
            Err(format!("publish {}: {e}", dst.display()))
        }
    }
}

pub(crate) fn package_path(cache_dir: &Path, key: &str) -> PathBuf {
    cache_dir.join("packages").join(format!("{key}.tplc"))
}

/// Copy a validated cache hit to `out`. Corrupt entries are ignored;
/// removing them is deliberately left to normal cache cleanup rather
/// than the compile hot path.
pub(crate) fn lookup(cache_dir: &Path, key: &str, out: &Path) -> Result<bool, String> {
    let cached = package_path(cache_dir, key);
    if !cached.is_file() || !package_valid(&cached) {
        return Ok(false);
    }
    atomic_copy(&cached, out)?;
    Ok(true)
}

fn prune(cache_dir: &Path) {
    let max_bytes = std::env::var("TPLC_COMPILE_CACHE_MAX_BYTES")
        .ok()
        .and_then(|v| v.parse::<u64>().ok())
        .unwrap_or(256 * 1024 * 1024);
    if max_bytes == 0 {
        return;
    }
    let dir = cache_dir.join("packages");
    let mut files: Vec<(u128, u64, PathBuf)> = Vec::new();
    if let Ok(rd) = std::fs::read_dir(&dir) {
        for e in rd.flatten() {
            let path = e.path();
            if !path.is_file() || path.extension().and_then(|x| x.to_str()) != Some("tplc") {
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
    /* Oldest-write-first. Hits do not refresh mtimes without another
    dependency/syscall, so a hot entry can occasionally be evicted and
    regenerated; correctness is unaffected and the cache stays bounded. */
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

pub(crate) fn store(cache_dir: &Path, key: &str, built: &Path) -> Result<(), String> {
    let cached = package_path(cache_dir, key);
    if cached.is_file() && package_valid(&cached) {
        return Ok(());
    }
    if !package_valid(built) {
        return Err(format!("not caching invalid package {}", built.display()));
    }
    atomic_copy(built, &cached)?;
    prune(cache_dir);
    Ok(())
}
