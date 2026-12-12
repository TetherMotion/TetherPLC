//! Compile/package cache behavior. These are behavioral tests, not
//! timing gates: hits must be byte-identical and input changes must
//! invalidate conservatively.

use serde_json::Value;
use std::io::Write;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

const TPLCC: &str = env!("CARGO_BIN_EXE_tplcc");

fn workdir(tag: &str) -> PathBuf {
    let nanos = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap()
        .as_nanos();
    let dir = std::env::temp_dir().join(format!(
        "tplcc_cache_test_{}_{}_{}",
        tag,
        std::process::id(),
        nanos
    ));
    std::fs::create_dir_all(&dir).unwrap();
    dir
}

fn write_src(dir: &Path, text: &str) -> PathBuf {
    let p = dir.join("main.st");
    std::fs::File::create(&p)
        .unwrap()
        .write_all(text.as_bytes())
        .unwrap();
    p
}

fn build(dir: &Path, src: &Path, out: &Path, cache: &Path, extra: &[&str]) -> (Value, bool) {
    let rt_cache = dir.join("rt-cache");
    let mut args = vec![
        "build".to_string(),
        src.display().to_string(),
        "-o".into(),
        out.display().to_string(),
        "--cache-dir".into(),
        cache.display().to_string(),
        "--json".into(),
    ];
    args.extend(extra.iter().map(|s| s.to_string()));
    let output = Command::new(TPLCC)
        .args(&args)
        .env("TPLC_CACHE_DIR", &rt_cache)
        .stdout(Stdio::piped())
        .stderr(Stdio::null())
        .output()
        .unwrap();
    let stdout = String::from_utf8(output.stdout).unwrap();
    let value =
        serde_json::from_str(&stdout).unwrap_or_else(|_| panic!("stdout not JSON: {stdout:?}"));
    (value, output.status.success())
}

fn contains_file(root: &Path, name: &str) -> bool {
    let mut stack = vec![root.to_path_buf()];
    while let Some(dir) = stack.pop() {
        for entry in std::fs::read_dir(dir).into_iter().flatten().flatten() {
            let path = entry.path();
            if path.is_dir() {
                stack.push(path);
            } else if path.file_name().and_then(|n| n.to_str()) == Some(name) {
                return true;
            }
        }
    }
    false
}

#[test]
fn package_cache_hit_is_byte_identical_and_source_change_misses() {
    let dir = workdir("hit");
    let cache = dir.join("compile-cache");
    let src1 = "PROGRAM P\nVAR x : INT; END_VAR\nx := 1;\nEND_PROGRAM\n";
    let src = write_src(&dir, src1);

    let out1 = dir.join("one.tplc");
    let (v, ok) = build(&dir, &src, &out1, &cache, &[]);
    assert!(ok, "{v}");
    assert_eq!(v["cache_hit"], false);

    let out2 = dir.join("two.tplc");
    let (v, ok) = build(&dir, &src, &out2, &cache, &[]);
    assert!(ok, "{v}");
    assert_eq!(v["cache_hit"], true);
    assert_eq!(std::fs::read(&out1).unwrap(), std::fs::read(&out2).unwrap());
    let cached_entries = std::fs::read_dir(cache.join("packages"))
        .unwrap()
        .flatten()
        .count();
    assert!(cached_entries >= 1);

    let src2 = "PROGRAM P\nVAR x : INT; END_VAR\nx := 2;\nEND_PROGRAM\n";
    write_src(&dir, src2);
    let out3 = dir.join("three.tplc");
    let (v, ok) = build(&dir, &src, &out3, &cache, &[]);
    assert!(ok, "{v}");
    assert_eq!(v["cache_hit"], false);
    assert_ne!(std::fs::read(&out1).unwrap(), std::fs::read(&out3).unwrap());
}

#[test]
fn rt_cache_is_populated_and_no_cache_bypasses_package_cache() {
    let dir = workdir("rt");
    let cache = dir.join("compile-cache");
    let src = write_src(
        &dir,
        "PROGRAM P\nVAR x : INT; END_VAR\nx := 1;\nEND_PROGRAM\n",
    );
    let out = dir.join("out.tplc");
    let (_, ok) = build(&dir, &src, &out, &cache, &[]);
    assert!(ok);
    assert!(contains_file(&dir.join("rt-cache"), "libtplc_rt.a"));

    let out2 = dir.join("out2.tplc");
    let (v, ok) = build(&dir, &src, &out2, &cache, &["--no-cache"]);
    assert!(ok, "{v}");
    assert!(v.get("cache_hit").is_none(), "{v}");
}

#[test]
fn deploy_map_is_part_of_the_cache_key() {
    let dir = workdir("deploymap");
    let cache = dir.join("compile-cache");
    let src = write_src(
        &dir,
        "PROGRAM P\nVAR x AT %QB0 : BYTE; END_VAR\nx := 1;\nEND_PROGRAM\n",
    );
    let map = dir.join("deploy.map");
    std::fs::write(
        &map,
        "image in 1 out 1\nout off=0 size=1 key=sim_out safe=zero\n",
    )
    .unwrap();
    let out1 = dir.join("one.tplc");
    let (v, ok) = build(
        &dir,
        &src,
        &out1,
        &cache,
        &["--deploy-map", map.to_str().unwrap()],
    );
    assert!(ok, "{v}");
    assert_eq!(v["cache_hit"], false);

    let out2 = dir.join("two.tplc");
    let (v, ok) = build(
        &dir,
        &src,
        &out2,
        &cache,
        &["--deploy-map", map.to_str().unwrap()],
    );
    assert!(ok, "{v}");
    assert_eq!(v["cache_hit"], true);
    assert_eq!(std::fs::read(&out1).unwrap(), std::fs::read(&out2).unwrap());

    std::fs::write(
        &map,
        "image in 1 out 1\nout off=0 size=1 key=other_out safe=zero\n",
    )
    .unwrap();
    let out3 = dir.join("three.tplc");
    let (v, ok) = build(
        &dir,
        &src,
        &out3,
        &cache,
        &["--deploy-map", map.to_str().unwrap()],
    );
    assert!(ok, "{v}");
    assert_eq!(v["cache_hit"], false);
    assert_ne!(std::fs::read(&out1).unwrap(), std::fs::read(&out3).unwrap());
}
