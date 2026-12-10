//! dump_layouts — emit every builtin FB's computed member layout as
//! `FB.member offset size` lines.  This is the machine-readable input
//! to the rt offset regeneration tooling: the rt keeps hard-coded
//! byte offsets that must mirror these layouts exactly.
use tplc_mir::layout::builtin_fb_layout;

fn main() {
    // enumerate via probe: the match arms in builtin_fb_layout are the
    // registry — keep this list in sync (it is verified complete by
    // the layout tests referencing every builtin at least once).
    let names: Vec<String> = Vec::new();
    let _ = names;
    // fallback: read names from argv, or scan the source of layout.rs
    let src = include_str!("../src/layout.rs");
    let mut fbs = Vec::new();
    for line in src.lines() {
        let t = line.trim();
        if t.starts_with('"') && t.contains("\" =>") {
            for part in t.split('|') {
                let p = part.trim();
                if let Some(end) = p.find("\" =>") {
                    let nm = &p[1..end];
                    if nm.chars().all(|c| c.is_ascii_alphanumeric() || c == '_') {
                        fbs.push(nm.to_string());
                    }
                }
            }
        }
    }
    fbs.sort();
    fbs.dedup();
    for name in &fbs {
        if let Some(l) = builtin_fb_layout(name) {
            for (member, (off, ty)) in &l.members {
                let kind = match ty {
                    tplc_mir::ir::Type::Str { .. } => "str",
                    tplc_mir::ir::Type::WStr { .. } => "wstr",
                    _ => "scalar",
                };
                println!("{} {} {} {} {}", name, member, off, ty.size(), kind);
            }
        }
    }
}
