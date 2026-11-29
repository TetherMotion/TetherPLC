use crate::helpers::*;
use std::collections::HashMap;
use std::process::ExitCode;
use tplc_mir::ir::{PouKind, Type};

/// `tplcc blocks` — POU catalog for external tools (the web IDE's
/// block palette). Compiles the given sources exactly like `check`
/// (mixed ST + FBD + `.tplc` library packages), then emits every
/// FUNCTION/FUNCTION_BLOCK interface as JSON:
///
///   tplcc blocks [--json] <src.st|project.fbd.json|lib.tplc>…
///
/// ```json
/// {"pous":N,"errors":N,"blocks":[{"name","kind","ret_ty","file",
///   "description","pins":[{"name","dir","ty","init","description"}]}],
///  "enums":{"NAME":["A","B"]}}
/// ```
///
/// `file` is the source the POU was declared in (for .tplc inputs the
/// embedded ST_SOURCES name), so a client can fetch the implementation
/// source for auto-attach. `description` is the comment block attached
/// to the declaration (nearest block naming the POU, else the file
/// header); pin descriptions come from trailing `//` comments in the
/// VAR sections. Warnings/diags do not fail the command — the catalog
/// is best-effort.
pub(crate) fn cmd_blocks(args: &[String]) -> ExitCode {
    let mut json_mode = false;
    let mut files: Vec<String> = Vec::new();
    for a in args {
        match a.as_str() {
            "--json" => json_mode = true,
            f => files.push(f.into()),
        }
    }
    if files.is_empty() {
        eprintln!("tplcc blocks: no sources");
        return ExitCode::from(2);
    }
    let mut srcs: Vec<(String, String)> = Vec::new();
    for f in &files {
        if f.ends_with(".tplc") {
            srcs.extend(lib_sources(f));
        } else {
            let bytes = std::fs::read(f).unwrap_or_else(|e| {
                eprintln!("error: {f}: {e}");
                std::process::exit(1);
            });
            let s = String::from_utf8_lossy(&bytes).into_owned();
            srcs.push((f.clone(), s));
        }
    }
    let mut docs: HashMap<String, StDoc> = HashMap::new();
    for (_, text) in &srcs {
        for (name, doc) in collect_st_docs(text) {
            docs.entry(name.to_uppercase()).or_insert(doc);
        }
    }
    let (mut out, eff) = compile_srcs(&srcs);
    let mut diags = std::mem::take(&mut out.diags);
    if !diags.iter().any(|d| d.severity == tplc_st::Severity::Error) {
        diags.extend(tplc_st::sema::check(&mut out.module));
    }
    let errs = diags
        .iter()
        .filter(|d| d.severity == tplc_st::Severity::Error)
        .count();

    use tplc_mir::ir::{Lit, Prov, VarKind};
    let lit_str = |l: &Lit| -> Option<String> {
        Some(match l {
            Lit::Bool(b) => {
                if *b {
                    "TRUE".into()
                } else {
                    "FALSE".into()
                }
            }
            Lit::Int(v) => v.to_string(),
            Lit::UInt(v) => v.to_string(),
            Lit::Real(v) => format!("{v:?}"),
            Lit::TimeNs(ns) => {
                const U: &[(&str, i64)] = &[
                    ("d", 86_400_000_000_000),
                    ("h", 3_600_000_000_000),
                    ("m", 60_000_000_000),
                    ("s", 1_000_000_000),
                    ("ms", 1_000_000),
                    ("us", 1_000),
                ];
                let mut rem = *ns;
                let mut parts = String::new();
                for (u, div) in U {
                    let v = rem / div;
                    if v > 0 {
                        parts += &format!("{v}{u}");
                        rem %= div;
                    }
                }
                if rem > 0 {
                    parts += &format!("{rem}ns");
                }
                if parts.is_empty() {
                    "T#0s".into()
                } else {
                    format!("T#{parts}")
                }
            }
            Lit::Str(s) => format!("'{}'", s.replace('\'', "''")),
            Lit::WStr(s) => format!("'{}'", s.replace('\'', "''")),
            Lit::EnumVal { val, .. } => val.clone(),
        })
    };
    let expr_lit = |e: &tplc_mir::ir::Expr| -> Option<String> {
        if let tplc_mir::ir::ExprKind::Lit(l) = &e.kind {
            lit_str(l)
        } else {
            None
        }
    };

    let mut blocks = Vec::new();
    let mut enums = serde_json::Map::new();
    for p in &out.module.pous {
        if p.kind == PouKind::Program {
            continue; // programs are tasks, not callable blocks
        }
        let doc = docs.get(&p.name.to_uppercase());
        let kind = match p.kind {
            PouKind::FunctionBlock => "fb",
            PouKind::Function => "function",
            PouKind::Program => unreachable!(),
        };
        let file = match &p.prov {
            Prov::St { file, .. } => eff
                .get(*file as usize)
                .map(|(n, _)| n.clone())
                .unwrap_or_default(),
            _ => String::new(),
        };
        // collect enum value sets for param-editor dropdowns
        for v in &p.iface {
            if let Type::Enum { name, values } = &v.ty {
                enums
                    .entry(name.clone())
                    .or_insert_with(|| serde_json::json!(values));
            }
        }
        let pins: Vec<serde_json::Value> = p
            .iface
            .iter()
            .filter(|v| matches!(v.kind, VarKind::Input | VarKind::Output | VarKind::InOut))
            .map(|v| {
                let dir = match v.kind {
                    VarKind::Input => "in",
                    VarKind::Output => "out",
                    VarKind::InOut => "inout",
                    _ => unreachable!(),
                };
                let mut o = serde_json::json!({
                    "name": v.name,
                    "dir": dir,
                    "ty": tplc_mir::ty::ty_str(&v.ty),
                });
                if let Some(init) = v.init.as_ref().and_then(expr_lit) {
                    o["init"] = serde_json::json!(init);
                }
                if let Some(desc) = doc.and_then(|d| d.pins.get(&v.name)) {
                    o["description"] = serde_json::json!(desc);
                }
                o
            })
            .collect();
        let mut block = serde_json::json!({
            "name": p.name,
            "kind": kind,
            "ret_ty": p.ret_ty.as_ref().map(tplc_mir::ty::ty_str),
            "file": file,
            "pins": pins,
        });
        if let Some(desc) = doc.and_then(|d| d.description.as_ref()) {
            block["description"] = serde_json::json!(desc);
        }
        blocks.push(block);
    }
    let cat = serde_json::json!({
        "pous": out.module.pous.len(),
        "errors": errs,
        "blocks": blocks,
        "enums": enums,
    });
    if json_mode {
        println!("{cat}");
    } else {
        for b in cat["blocks"].as_array().unwrap() {
            let pins = b["pins"].as_array().map(|p| p.len()).unwrap_or(0);
            println!(
                "{} {} ({} pins){}",
                b["kind"].as_str().unwrap_or("?"),
                b["name"].as_str().unwrap_or("?"),
                pins,
                if b["file"].as_str().unwrap_or("").is_empty() {
                    String::new()
                } else {
                    format!("  [{}]", b["file"].as_str().unwrap())
                }
            );
        }
        eprintln!("{} pou(s), {errs} error(s)", cat["pous"]);
    }
    if errs > 0 {
        ExitCode::FAILURE
    } else {
        ExitCode::SUCCESS
    }
}

#[derive(Default)]
struct StDoc {
    description: Option<String>,
    pins: HashMap<String, String>,
}

struct CommentBlock {
    end: usize,
    lines: Vec<String>,
}

fn strip_kw<'a>(s: &'a str, kw: &str) -> Option<&'a str> {
    if !s
        .get(..kw.len())
        .is_some_and(|p| p.eq_ignore_ascii_case(kw))
    {
        return None;
    }
    let rest = s.get(kw.len()..)?;
    if rest.is_empty() || !rest.chars().next().is_some_and(|c| c.is_whitespace()) {
        return None;
    }
    Some(rest.trim_start())
}

fn decl_at(line: &str) -> Option<&str> {
    let t = line.trim_start();
    let rest = strip_kw(t, "FUNCTION_BLOCK").or_else(|| strip_kw(t, "FUNCTION"))?;
    let end = rest
        .find(|c: char| !(c.is_ascii_alphanumeric() || c == '_'))
        .unwrap_or(rest.len());
    (end > 0).then_some(&rest[..end])
}

fn comment_blocks(lines: &[&str]) -> Vec<CommentBlock> {
    let mut out = Vec::new();
    let mut i = 0;
    while i < lines.len() {
        let t = lines[i].trim_start();
        if t.starts_with("//") {
            let mut body = Vec::new();
            while i < lines.len() {
                let t = lines[i].trim_start();
                if !t.starts_with("//") {
                    break;
                }
                body.push(t[2..].trim().to_string());
                i += 1;
            }
            out.push(CommentBlock {
                end: i - 1,
                lines: body,
            });
        } else if t.starts_with("(*") {
            let mut body = Vec::new();
            let first = t[2..].to_string();
            if let Some(j) = first.find("*)") {
                body.push(first[..j].trim().to_string());
                i += 1;
            } else {
                body.push(first.trim().to_string());
                i += 1;
                while i < lines.len() {
                    let t = lines[i].trim_start();
                    if let Some(j) = t.find("*)") {
                        body.push(t[..j].trim().trim_start_matches('*').trim().to_string());
                        i += 1;
                        break;
                    }
                    body.push(t.trim_start_matches('*').trim().to_string());
                    i += 1;
                }
            }
            out.push(CommentBlock {
                end: i.saturating_sub(1),
                lines: body,
            });
        } else {
            i += 1;
        }
    }
    out
}

fn clean_doc(lines: &[String], name: &str) -> String {
    let mut out: Vec<String> = Vec::new();
    for raw in lines {
        let mut s = raw.trim().to_string();
        if s.is_empty() {
            if !out.is_empty() && out.last().is_some_and(|l| !l.is_empty()) {
                out.push(String::new());
            }
            continue;
        }
        if s.chars()
            .all(|c| matches!(c, '=' | '-' | '*' | '#' | '_' | '~' | ' '))
        {
            continue;
        }
        s = s
            .trim_start_matches(|c| matches!(c, '=' | '-' | '*' | '#' | '_' | '~' | ' '))
            .trim_end_matches(|c| matches!(c, '=' | '-' | '*' | '#' | '_' | '~' | ' '))
            .trim()
            .to_string();
        if !s.is_empty() {
            out.push(s);
        }
    }
    while out.first().is_some_and(|l| l.is_empty()) {
        out.remove(0);
    }
    while out.last().is_some_and(|l| l.is_empty()) {
        out.pop();
    }
    if let Some(first) = out.iter_mut().find(|l| !l.is_empty()) {
        if first
            .get(..name.len())
            .is_some_and(|p| p.eq_ignore_ascii_case(name))
        {
            let rest = first
                .get(name.len()..)
                .unwrap_or("")
                .trim_start_matches(|c: char| {
                    c.is_whitespace() || matches!(c, '-' | '—' | '–' | ':' | '=')
                });
            *first = rest.to_string();
        }
    }
    while out.first().is_some_and(|l| l.is_empty()) {
        out.remove(0);
    }
    out.join("\n").trim().to_string()
}

fn doc_for(blocks: &[CommentBlock], decl_idx: usize, name: &str) -> Option<String> {
    let up = name.to_uppercase();
    let mut immediate = None;
    let mut named = None;
    for b in blocks.iter().filter(|b| b.end < decl_idx).rev() {
        let raw = b.lines.join("\n");
        let text = clean_doc(&b.lines, name);
        if text.is_empty() {
            continue;
        }
        if raw.to_uppercase().contains(&up) {
            named = Some(text);
            break;
        }
        if immediate.is_none() && decl_idx.saturating_sub(b.end) <= 2 {
            immediate = Some(text);
        }
    }
    named.or(immediate).or_else(|| {
        blocks
            .first()
            .map(|b| clean_doc(&b.lines, name))
            .filter(|s| !s.is_empty())
    })
}

fn pin_docs(lines: &[&str], decl_idx: usize) -> HashMap<String, String> {
    let mut out = HashMap::new();
    let mut in_vars = false;
    for line in &lines[decl_idx + 1..] {
        let t = line.trim_start();
        if t.starts_with("END_FUNCTION") {
            break;
        }
        let kw = t
            .split(|c: char| !(c.is_ascii_alphanumeric() || c == '_'))
            .next()
            .unwrap_or("")
            .to_ascii_uppercase();
        if matches!(kw.as_str(), "VAR_INPUT" | "VAR_OUTPUT" | "VAR_IN_OUT") {
            in_vars = true;
            continue;
        }
        if kw == "END_VAR" || kw == "VAR" || kw == "VAR_TEMP" {
            in_vars = false;
            continue;
        }
        if !in_vars {
            continue;
        }
        let Some((code, comment)) = line.split_once("//") else {
            continue;
        };
        let desc = comment.trim();
        let Some(colon) = code.find(':') else {
            continue;
        };
        if desc.is_empty() {
            continue;
        }
        for n in code[..colon].split(',') {
            let n = n.trim();
            if !n.is_empty() && n.chars().all(|c| c.is_ascii_alphanumeric() || c == '_') {
                out.insert(n.to_string(), desc.to_string());
            }
        }
    }
    out
}

fn collect_st_docs(src: &str) -> HashMap<String, StDoc> {
    let lines: Vec<&str> = src.lines().collect();
    let blocks = comment_blocks(&lines);
    let mut out = HashMap::new();
    for (i, line) in lines.iter().enumerate() {
        let Some(name) = decl_at(line) else {
            continue;
        };
        out.insert(
            name.to_string(),
            StDoc {
                description: doc_for(&blocks, i, name),
                pins: pin_docs(&lines, i),
            },
        );
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    const SRC: &str = r#"
// file header — shared helpers
//
// FB_Header is described by the file header when no local doc exists.

TYPE ST_Part : STRUCT
    X : REAL;  // part x
END_STRUCT
END_TYPE

// ---- FB_Header: use the header fallback ----
// Second line of the header fallback.
FUNCTION_BLOCK FB_Header
VAR_INPUT
    A : REAL;      // first input
    B, C : BOOL;   // shared switch
END_VAR
VAR_OUTPUT
    Q : REAL;      // result
END_VAR
END_FUNCTION_BLOCK

// F_Clamp — clamp X to LO..HI.
FUNCTION F_Clamp : REAL
VAR_INPUT
    X : REAL;
END_VAR
F_Clamp := X;
END_FUNCTION
"#;

    #[test]
    fn extracts_declaration_and_pin_docs() {
        let docs = collect_st_docs(SRC);
        let fb = docs.get("FB_Header").unwrap();
        let desc = fb.description.as_deref().unwrap();
        assert!(desc.contains("use the header fallback"), "{desc}");
        assert!(desc.contains("Second line"), "{desc}");
        assert_eq!(fb.pins.get("A").map(String::as_str), Some("first input"));
        assert_eq!(fb.pins.get("B").map(String::as_str), Some("shared switch"));
        assert_eq!(fb.pins.get("C").map(String::as_str), Some("shared switch"));
        assert_eq!(fb.pins.get("Q").map(String::as_str), Some("result"));

        let f = docs.get("F_Clamp").unwrap();
        assert_eq!(f.description.as_deref(), Some("clamp X to LO..HI."));
    }
}
