//! `--source-bundle` embeds the complete authoring document
//! (`tplc.sources.v1`) in the program package's SourceManifest section
//! (0x0040) — provenance for diff/audit/re-open. `StSources` remains
//! the compile-input bundle. The package cache must key the bundle so a
//! screens-only change cannot return a stale artifact.

use std::io::Write;
use std::process::{Command, Stdio};

const TPLCC: &str = env!("CARGO_BIN_EXE_tplcc");

fn build(dir: &std::path::Path, out: &str, cache: Option<&str>) -> Vec<u8> {
    let mut args = vec![
        "build".to_string(),
        "-o".to_string(),
        out.to_string(),
        "--source-bundle".to_string(),
        "bundle.json".to_string(),
        "p.st".to_string(),
    ];
    if let Some(c) = cache {
        args.push("--cache-dir".into());
        args.push(c.into());
    }
    let res = Command::new(TPLCC)
        .args(&args)
        .current_dir(dir)
        .stdout(Stdio::null())
        .stderr(Stdio::piped())
        .output()
        .unwrap();
    assert!(
        res.status.success(),
        "tplcc build failed: {}",
        String::from_utf8_lossy(&res.stderr)
    );
    std::fs::read(dir.join(out)).unwrap()
}

fn section(bytes: &[u8]) -> Vec<u8> {
    let pkg = tplc_pkg::Package::parse(bytes).unwrap();
    pkg.section(tplc_pkg::SectionType::SourceManifest)
        .expect("SourceManifest section missing")
        .data
        .to_vec()
}

#[test]
fn source_bundle_is_embedded_in_package() {
    let dir = std::env::temp_dir().join(format!("tplcc_srcbundle_{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let src = dir.join("p.st");
    std::fs::File::create(&src)
        .unwrap()
        .write_all(b"PROGRAM P\nVAR x : INT; END_VAR\nx := 1;\nEND_PROGRAM\n")
        .unwrap();
    let bundle = br#"{"schema":"tplc.sources.v1","project":{"name":"p"},"ui":{"fbd":{"pous":[]},"screens":[{"version":"hmi.screen.v1","name":"main","w":800,"h":480,"widgets":[]}]}}"#;
    std::fs::write(dir.join("bundle.json"), bundle).unwrap();

    let bytes = build(&dir, "out.tplc", None);
    assert_eq!(section(&bytes), bundle);
}

#[test]
fn source_bundle_change_invalidates_the_package_cache() {
    let dir = std::env::temp_dir().join(format!("tplcc_srcbundle_cache_{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    std::fs::File::create(dir.join("p.st"))
        .unwrap()
        .write_all(b"PROGRAM P\nVAR x : INT; END_VAR\nx := 1;\nEND_PROGRAM\n")
        .unwrap();
    let cache = dir.join("cache");
    let cache_s = cache.to_string_lossy().to_string();

    let a = br#"{"schema":"tplc.sources.v1","ui":{"screens":[{"version":"hmi.screen.v1","name":"a","w":800,"h":480,"widgets":[]}]}}"#;
    std::fs::write(dir.join("bundle.json"), a).unwrap();
    let first = build(&dir, "a.tplc", Some(&cache_s));
    assert_eq!(section(&first), a);

    /* screens-only change: same sources, different provenance */
    let b = br#"{"schema":"tplc.sources.v1","ui":{"screens":[{"version":"hmi.screen.v1","name":"b","w":800,"h":480,"widgets":[]}]}}"#;
    std::fs::write(dir.join("bundle.json"), b).unwrap();
    let second = build(&dir, "b.tplc", Some(&cache_s));
    assert_eq!(section(&second), b, "cache returned a stale SourceManifest");
}
