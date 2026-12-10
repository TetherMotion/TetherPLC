//! Lazy binary-library packaging behind the compile cache.
//!
//! `--libdir` source hits are correct but make every application build
//! recompile library bodies. When a compile cache is available, rewrite
//! those hits into cached `kind=library` packages: a recursive
//! `tplcc build --library` performs the one-time package build, while
//! the application consumes the resulting bitcode/object through the
//! normal precompiled-library path. `TPLC_NO_LIBPKG_CACHE=1` disables
//! the rewrite (also used inside the recursive compiler invocation).

use sha2::{Digest, Sha256};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

fn hash_part(h: &mut Sha256, bytes: &[u8]) {
    h.update((bytes.len() as u64).to_le_bytes());
    h.update(bytes);
}

fn hash_str(h: &mut Sha256, s: &str) {
    hash_part(h, s.as_bytes());
}

/// Key the cached package by everything that can change its content:
/// the library source, every source/package visible in the libdirs
/// (dependencies are embedded into library packages), target/semantic
/// flags, and the compiler binary identity.
fn package_key(
    src: &Path,
    libdirs: &[String],
    target: &str,
    checked_arith: bool,
) -> Option<String> {
    let mut h = Sha256::new();
    h.update(b"tplc-libpkg-cache-v1\0");
    hash_str(&mut h, env!("CARGO_PKG_VERSION"));
    if let Ok(exe) = std::env::current_exe() {
        hash_str(&mut h, &exe.display().to_string());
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
    hash_str(&mut h, target);
    h.update([u8::from(checked_arith)]);
    hash_str(&mut h, &src.display().to_string());
    hash_part(&mut h, &std::fs::read(src).ok()?);

    let mut inputs: Vec<PathBuf> = Vec::new();
    for dir in libdirs {
        if let Ok(rd) = std::fs::read_dir(dir) {
            for e in rd.flatten() {
                let p = e.path();
                let n = p.file_name().and_then(|x| x.to_str()).unwrap_or("");
                if n.ends_with(".st") || n.ends_with(".tplc") {
                    inputs.push(p);
                }
            }
        }
    }
    inputs.sort();
    for p in inputs {
        hash_str(&mut h, &p.display().to_string());
        hash_part(&mut h, &std::fs::read(&p).ok()?);
    }
    let digest = h.finalize();
    let mut out = String::with_capacity(digest.len() * 2);
    for b in digest {
        out.push_str(&format!("{b:02x}"));
    }
    Some(out)
}

fn prune_libpkgs(dir: &Path) {
    let max_bytes = std::env::var("TPLC_COMPILE_CACHE_MAX_BYTES")
        .ok()
        .and_then(|v| v.parse::<u64>().ok())
        .unwrap_or(256 * 1024 * 1024);
    if max_bytes == 0 {
        return;
    }
    let mut files: Vec<(u128, u64, PathBuf)> = Vec::new();
    if let Ok(rd) = std::fs::read_dir(dir) {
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

fn valid_library_package(path: &Path, target: &str) -> bool {
    crate::libs::pkg_meta(path)
        .map(|m| m.kind == "library" && m.triple == target)
        .unwrap_or(false)
        && crate::libs::pkg_bitcode(path).is_some()
}

/// Return a cached binary package for `src`, building it through the
/// ordinary `tplcc build --library` CLI when missing. Failures fall
/// back to source inclusion by returning None.
fn package_for_source(
    src: &Path,
    libdirs: &[String],
    cache_dir: &Path,
    target: &str,
    target_arg: Option<&str>,
    checked_arith: bool,
) -> Option<(PathBuf, bool)> {
    let key = package_key(src, libdirs, target, checked_arith)?;
    let dir = cache_dir.join("libpkgs");
    std::fs::create_dir_all(&dir).ok()?;
    let out = dir.join(format!("{key}.tplc"));
    if out.is_file() && valid_library_package(&out, target) {
        return Some((out, true));
    }

    let exe = std::env::current_exe().ok()?;
    let stem = src
        .file_stem()
        .and_then(|s| s.to_str())
        .unwrap_or("library");
    let nanos = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.subsec_nanos())
        .unwrap_or(0);
    let tmp = dir.join(format!(".{key}.tmp-{}-{nanos}.tplc", std::process::id()));
    let mut cmd = Command::new(exe);
    cmd.arg("build")
        .arg("--library")
        .arg("--name")
        .arg(stem)
        .arg("--cache-dir")
        .arg(cache_dir)
        .arg(src)
        .arg("-o")
        .arg(&tmp)
        .env("TPLC_NO_LIBPKG_CACHE", "1")
        .stdout(Stdio::null())
        .stderr(Stdio::piped());
    if let Some(t) = target_arg {
        cmd.arg("--target").arg(t);
    }
    if checked_arith {
        cmd.arg("--checked-arith");
    }
    for d in libdirs {
        cmd.arg("--libdir").arg(d);
    }
    let output = cmd.output().ok()?;
    if !output.status.success() || !tmp.is_file() {
        let _ = std::fs::remove_file(&tmp);
        return None;
    }
    if std::fs::rename(&tmp, &out).is_err() {
        let _ = std::fs::copy(&tmp, &out).ok()?;
        let _ = std::fs::remove_file(&tmp);
    }
    if valid_library_package(&out, target) {
        prune_libpkgs(&dir);
        Some((out, false))
    } else {
        None
    }
}

/// Replace pulled `.st` sources with generated binary packages where
/// possible. Returns human-readable rewrite notes for verbose stderr.
pub(crate) fn rewrite_pulled_sources(
    pulled: &[String],
    srcs: &mut Vec<(String, String)>,
    lib_pkgs: &mut Vec<String>,
    libdirs: &[String],
    cache_dir: &Path,
    target: &str,
    target_arg: Option<&str>,
    checked_arith: bool,
) -> Vec<String> {
    let mut notes = Vec::new();
    if std::env::var_os("TPLC_NO_LIBPKG_CACHE").is_some() {
        return notes;
    }
    for pulled_src in pulled {
        if !pulled_src.ends_with(".st") {
            continue;
        }
        let src_path = PathBuf::from(pulled_src);
        let Some((pkg, cache_hit)) = package_for_source(
            &src_path,
            libdirs,
            cache_dir,
            target,
            target_arg,
            checked_arith,
        ) else {
            continue;
        };
        if let Some(pos) = srcs.iter().position(|(name, _)| name == pulled_src) {
            srcs.remove(pos);
        } else {
            continue;
        }
        let pkg = pkg.display().to_string();
        if !lib_pkgs.iter().any(|p| p == &pkg) {
            lib_pkgs.push(pkg.clone());
        }
        notes.push(format!(
            "{pulled_src} → {pkg} ({})",
            if cache_hit { "cache hit" } else { "built" }
        ));
    }
    notes
}
