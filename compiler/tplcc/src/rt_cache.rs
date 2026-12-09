//! Persistent cache for the `tplc-rt` staticlib.
//!
//! The archive is pure input to the final host link, so rebuilding it
//! for every application package is wasted work. Correct invalidation
//! matters more than saving the last few milliseconds, though: the key
//! includes the flattened runtime source, linker-visible codegen flags and
//! host triple. The rustc version is recorded as cache metadata when the
//! archive is built, but is not part of the hit key: the artifact is a
//! fully static object archive, not rustc metadata, so archives remain
//! link-compatible across rustc upgrades.

use sha2::{Digest, Sha256};
use std::path::{Path, PathBuf};

fn hex32(digest: sha2::digest::Output<Sha256>) -> String {
    let mut out = String::with_capacity(64);
    for b in digest {
        out.push_str(&format!("{b:02x}"));
    }
    out
}

fn cache_root() -> PathBuf {
    if let Some(d) = std::env::var_os("TPLC_CACHE_DIR") {
        return PathBuf::from(d);
    }
    if let Some(d) = std::env::var_os("XDG_CACHE_HOME") {
        return PathBuf::from(d).join("tplc");
    }
    if let Some(d) = std::env::var_os("HOME") {
        return PathBuf::from(d).join(".cache").join("tplc");
    }
    std::env::temp_dir().join("tplc-cache")
}

fn rustc_verbose_version() -> Result<String, String> {
    let out = std::process::Command::new("rustc")
        .arg("-vV")
        .output()
        .map_err(|e| format!("rustc -vV: {e}"))?;
    if !out.status.success() {
        return Err(format!(
            "rustc -vV failed: {}",
            String::from_utf8_lossy(&out.stderr)
        ));
    }
    String::from_utf8(out.stdout).map_err(|e| format!("rustc -vV output: {e}"))
}

fn compile_archive(src: &Path, out: &Path) -> Result<(), String> {
    let rc = std::process::Command::new("rustc")
        .args([
            "--edition",
            "2021",
            "--crate-type",
            "staticlib",
            "-C",
            "panic=abort",
            "-C",
            "opt-level=2",
            "--cfg",
            "feature=\"nostd\"",
        ])
        .arg(src)
        .arg("-o")
        .arg(out)
        .output()
        .map_err(|e| format!("rustc for tplc-rt: {e}"))?;
    if !rc.status.success() {
        return Err(format!(
            "rt build: {}",
            String::from_utf8_lossy(&rc.stderr)
        ));
    }
    Ok(())
}

fn compile_uncached(tmp: &Path) -> Result<PathBuf, String> {
    const RT_SRC: &[u8] = include_bytes!(concat!(env!("OUT_DIR"), "/tplc_rt_flat.rs"));
    let src = tmp.join("tplc_rt.rs");
    std::fs::write(&src, RT_SRC).map_err(|e| format!("write rt source: {e}"))?;
    let archive = tmp.join("libtplc_rt.a");
    compile_archive(&src, &archive)?;
    Ok(archive)
}

/// Return a reusable `libtplc_rt.a`. Concurrent compilers may duplicate
/// one build, but the publish step is an atomic rename within one cache
/// directory, so readers never observe a partial archive.
pub(crate) fn prepare_rt_archive(tmp: &Path) -> Result<PathBuf, String> {
    const RT_SRC: &[u8] = include_bytes!(concat!(env!("OUT_DIR"), "/tplc_rt_flat.rs"));

    if std::env::var_os("TPLC_RT_NO_CACHE").is_some() {
        return compile_uncached(tmp);
    }

    let mut h = Sha256::new();
    h.update(b"tplc-rt-staticlib-v1\0");
    h.update(b"panic=abort,opt-level=2,nostd\0");
    h.update(tplc_codegen::llvm_emit::host_triple().as_bytes());
    h.update(RT_SRC);
    let key = hex32(h.finalize());

    let dir = cache_root().join("rt").join(key);
    let archive = dir.join("libtplc_rt.a");
    if archive.is_file() {
        return Ok(archive);
    }
    if let Err(e) = std::fs::create_dir_all(&dir) {
        eprintln!("tplcc: warning: rt cache unavailable ({e}); building uncached");
        return compile_uncached(tmp);
    }

    let nanos = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.subsec_nanos())
        .unwrap_or(0);
    let work = cache_root()
        .join("rt")
        .join(format!(".build-{}-{nanos}", std::process::id()));
    if let Err(e) = std::fs::create_dir_all(&work) {
        eprintln!("tplcc: warning: rt cache unavailable ({e}); building uncached");
        return compile_uncached(tmp);
    }
    let src = work.join("tplc_rt.rs");
    let staged = work.join("libtplc_rt.a");
    let result = (|| {
        std::fs::write(&src, RT_SRC).map_err(|e| format!("write rt source: {e}"))?;
        compile_archive(&src, &staged)?;
        if let Ok(version) = rustc_verbose_version() {
            let _ = std::fs::write(dir.join("rustc-version.txt"), version);
        }
        match std::fs::rename(&staged, &archive) {
            Ok(()) => Ok(()),
            Err(e) if archive.is_file() => {
                // Another compiler won the race with identical output.
                let _ = e;
                Ok(())
            }
            Err(e) => Err(format!("publish rt cache: {e}")),
        }
    })();
    let _ = std::fs::remove_dir_all(&work);
    result?;

    if archive.is_file() {
        Ok(archive)
    } else {
        Err("rt cache publish did not produce libtplc_rt.a".into())
    }
}
