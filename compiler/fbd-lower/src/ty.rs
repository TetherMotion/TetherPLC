//! IEC type-name, literal, and AT-address parsers for `fbd.v1`
//! string fields (`IfaceVar.ty`, `Block.params`, `Block.at`).

use std::collections::BTreeSet;
use tplc_mir::ir::{At, AtRegion, Lit, Type};

/// `INT`, `ARRAY[0..9] OF BOOL`, `TON` → `Type`. `fb_names` holds
/// user-declared FB POU names; builtin names resolve without listing.
pub fn parse_type(s: &str, fb_names: &BTreeSet<String>) -> Result<Type, String> {
    let t = s.trim();
    let up = t.to_ascii_uppercase();
    if let Some(inner) = up.strip_prefix("ARRAY") {
        let inner = inner.trim_start();
        let Some(bopen) = inner.find('[') else {
            return Err(format!("malformed ARRAY type {t}"));
        };
        let bclose = inner
            .find(']')
            .ok_or_else(|| format!("malformed ARRAY type {t}"))?;
        let bounds = &inner[bopen + 1..bclose];
        let (lo, hi) = bounds
            .split_once("..")
            .ok_or_else(|| format!("ARRAY bounds need lo..hi in {t}"))?;
        let lo: i64 = lo.trim().parse().map_err(|_| format!("bad bound {lo}"))?;
        let hi: i64 = hi.trim().parse().map_err(|_| format!("bad bound {hi}"))?;
        let rest = inner[bclose + 1..].trim();
        let elem = rest
            .strip_prefix("OF")
            .or_else(|| rest.strip_prefix("of"))
            .ok_or_else(|| format!("ARRAY needs OF in {t}"))?;
        return Ok(Type::Array {
            elem: Box::new(parse_type(elem.trim(), fb_names)?),
            lo,
            hi,
        });
    }
    if let Some(cap) = up
        .strip_prefix("STRING")
        .or_else(|| up.strip_prefix("WSTRING"))
        .and_then(|r| parse_cap(r.trim()))
    {
        return Ok(Type::Str { cap });
    }
    match up.as_str() {
        "BOOL" => Ok(Type::Bool),
        "SINT" => Ok(Type::Int {
            signed: true,
            bits: 8,
        }),
        "INT" => Ok(Type::Int {
            signed: true,
            bits: 16,
        }),
        "DINT" => Ok(Type::Int {
            signed: true,
            bits: 32,
        }),
        "LINT" => Ok(Type::Int {
            signed: true,
            bits: 64,
        }),
        "USINT" | "BYTE" => Ok(Type::Int {
            signed: false,
            bits: 8,
        }),
        "UINT" | "WORD" => Ok(Type::Int {
            signed: false,
            bits: 16,
        }),
        "UDINT" | "DWORD" => Ok(Type::Int {
            signed: false,
            bits: 32,
        }),
        "ULINT" | "LWORD" => Ok(Type::Int {
            signed: false,
            bits: 64,
        }),
        "REAL" => Ok(Type::Real { bits: 32 }),
        "LREAL" => Ok(Type::Real { bits: 64 }),
        "TIME" | "DATE" | "TOD" | "TIME_OF_DAY" | "DT" | "DATE_AND_TIME" => Ok(Type::Time),
        _ => {
            let name = t.to_string();
            let is_fb = fb_names.contains(&name.to_ascii_uppercase())
                || tplc_mir::layout::builtin_fb_layout(&name.to_ascii_uppercase()).is_some();
            if is_fb {
                Ok(Type::Fb { name })
            } else {
                Err(format!("unknown type {t}"))
            }
        }
    }
}

/// `STRING[80]` / `STRING(80)` / bare `STRING` (default 80).
fn parse_cap(r: &str) -> Option<u16> {
    if r.is_empty() {
        return Some(80);
    }
    let inner = r
        .strip_prefix('[')
        .and_then(|s| s.strip_suffix(']'))
        .or_else(|| r.strip_prefix('(').and_then(|s| s.strip_suffix(')')))?;
    inner.trim().parse().ok()
}

/// `%IX0.0` / `%QB3` / `%MD16` → `At`. Width codes X B W D L.
pub fn parse_at(s: &str) -> Option<At> {
    let s = s.trim();
    let s = s.strip_prefix('%')?;
    let region = match s.chars().next()? {
        'I' => AtRegion::I,
        'Q' => AtRegion::Q,
        'M' => AtRegion::M,
        _ => return None,
    };
    let s = &s[1..];
    let width = s.chars().next()?;
    if !matches!(width, 'X' | 'B' | 'W' | 'D' | 'L') {
        return None;
    }
    let s = &s[1..];
    let (byte, bit) = match s.split_once('.') {
        Some((b, bit)) => (b.parse().ok()?, Some(bit.parse().ok()?)),
        None => (s.parse().ok()?, None),
    };
    Some(At {
        region,
        byte,
        bit,
        width,
    })
}

/// Declared type implied by an AT width code (for located vars with no
/// declared type): X→BOOL, B→BYTE, W→WORD, D→DWORD, L→LWORD.
pub fn ty_for_width(width: char) -> Type {
    match width {
        'X' => Type::Bool,
        'B' => Type::Int {
            signed: false,
            bits: 8,
        },
        'W' => Type::Int {
            signed: false,
            bits: 16,
        },
        'D' => Type::Int {
            signed: false,
            bits: 32,
        },
        _ => Type::Int {
            signed: false,
            bits: 64,
        },
    }
}

/// `T#200ms`, `42`, `3.14`, `TRUE`, `'text'`, `16#FF`, `DINT#5` → `Lit`.
/// Typed prefixes (`INT#`) are annotations — the payload parses as the
/// base form, sema coerces to the declared type.
pub fn parse_lit(s: &str) -> Result<Lit, String> {
    let t = s.trim();
    if t.is_empty() {
        return Err("empty literal".into());
    }
    let (neg, t) = match t.strip_prefix('-') {
        Some(r) => (true, r.trim()),
        None => (false, t.strip_prefix('+').unwrap_or(t).trim()),
    };
    if let Some((pre, rest)) = t.split_once('#') {
        let pu = pre.to_ascii_uppercase();
        if pu == "T" || pu == "TIME" {
            let ns = parse_duration(rest)?;
            return Ok(Lit::TimeNs(if neg { -ns } else { ns }));
        }
        match pu.as_str() {
            "2" | "8" | "16" => {
                let radix = pu.parse::<u32>().unwrap();
                let clean: String = rest.chars().filter(|c| *c != '_').collect();
                let v = u64::from_str_radix(&clean, radix)
                    .map_err(|_| format!("bad based literal {t}"))?;
                return Ok(Lit::UInt(v));
            }
            _ => {
                // typed literal prefix: `INT#5`, `DINT#-2` — parse payload
                return parse_lit(rest).map(|l| match (l, neg) {
                    (Lit::Int(v), true) => Lit::Int(-v),
                    (Lit::UInt(v), true) => Lit::Int(-(v as i64)),
                    (other, _) => other,
                });
            }
        }
    }
    if t.eq_ignore_ascii_case("TRUE") {
        return Ok(Lit::Bool(true));
    }
    if t.eq_ignore_ascii_case("FALSE") {
        return Ok(Lit::Bool(false));
    }
    if let Some(inner) = t.strip_prefix('\'').and_then(|s| s.strip_suffix('\'')) {
        return Ok(Lit::Str(inner.replace("''", "'")));
    }
    let clean: String = t.chars().filter(|c| *c != '_').collect();
    /* bare durations (`3s`, `200ms`, `1.5s`, `1h30m`) are unambiguous —
       no integer/real literal carries trailing unit letters — so the
       `T#` prefix is optional in param fields. Exact numeric forms keep
       their existing meaning first; digit-led non-numerics parse as a
       duration and malformed ones error with the accepted forms. */
    if clean.contains('.') || clean.contains('e') || clean.contains('E') {
        if let Ok(v) = clean.parse::<f64>() {
            return Ok(Lit::Real(if neg { -v } else { v }));
        }
    } else if let Ok(v) = clean.parse::<i64>() {
        return Ok(Lit::Int(if neg { -v } else { v }));
    }
    if looks_like_duration(&clean) {
        let ns = parse_duration(&clean)?;
        return Ok(Lit::TimeNs(if neg { -ns } else { ns }));
    }
    if clean.contains('.') || clean.contains('e') || clean.contains('E') {
        return Err(format!("bad real literal {t}"));
    }
    Err(format!("bad literal {t}"))
}

/// `200ms`, `1s`, `1.5s`, `1h30m`, `2m` → nanoseconds. Forgiving by
/// design: case-insensitive, whitespace/underscores are noise
/// (`1h 30m`, `1h_30m`), long unit names accepted (`2 minutes`), and
/// an ISO-ish `PT` prefix is optional.
fn parse_duration(s: &str) -> Result<i64, String> {
    let hint = |detail: &str| {
        format!(
            "bad duration {s}: {detail} — use forms like 3s, 500ms, 1h30m (optionally T#-prefixed)"
        )
    };
    let squashed = s
        .chars()
        .filter(|c| !c.is_whitespace() && *c != '_')
        .collect::<String>()
        .to_lowercase();
    let mut rest = squashed.as_str();
    if rest.len() > 2 && rest.starts_with("pt") && rest.as_bytes()[2].is_ascii_digit() {
        rest = &rest[2..];
    }
    if rest.is_empty() {
        return Err(hint("missing duration"));
    }
    let (negative, mut rest) = match rest.strip_prefix('-') {
        Some(r) => (true, r),
        None => (false, rest.strip_prefix('+').unwrap_or(rest)),
    };
    let mut total = 0f64;
    let mut parts = 0u32;
    while !rest.is_empty() {
        let Some((num, nlen)) = scan_duration_number(rest) else {
            return Err(hint("expected a number"));
        };
        rest = &rest[nlen..];
        let Some((unit, ulen)) = scan_duration_unit(rest) else {
            return Err(hint("expected a unit after the number"));
        };
        let Some(factor) = duration_unit_ns(unit) else {
            return Err(hint(&format!("unknown unit '{unit}'")));
        };
        total += num * factor as f64;
        parts += 1;
        rest = &rest[ulen..];
    }
    if parts == 0 {
        return Err(hint("missing duration"));
    }
    if !total.is_finite() || total > i64::MAX as f64 {
        return Err(hint("duration out of range"));
    }
    Ok(if negative {
        -(total as i64)
    } else {
        total as i64
    })
}

fn looks_like_duration(s: &str) -> bool {
    let t = s.trim_start();
    let t = if t.get(..2).is_some_and(|p| p.eq_ignore_ascii_case("pt")) {
        t[2..].trim_start()
    } else {
        t
    };
    t.chars()
        .next()
        .is_some_and(|c| c.is_ascii_digit() || c == '.')
}

fn scan_duration_number(s: &str) -> Option<(f64, usize)> {
    let bytes = s.as_bytes();
    let mut i = 0usize;
    while bytes.get(i).is_some_and(u8::is_ascii_digit) {
        i += 1;
    }
    let int_digits = i;
    let mut frac_digits = 0usize;
    if bytes.get(i) == Some(&b'.') {
        i += 1;
        let start = i;
        while bytes.get(i).is_some_and(u8::is_ascii_digit) {
            i += 1;
        }
        frac_digits = i - start;
    }
    if int_digits + frac_digits == 0 {
        return None;
    }
    if bytes.get(i) == Some(&b'e') {
        let exp_start = i;
        i += 1;
        if matches!(bytes.get(i), Some(b'+' | b'-')) {
            i += 1;
        }
        let digits = i;
        while bytes.get(i).is_some_and(u8::is_ascii_digit) {
            i += 1;
        }
        if i == digits {
            i = exp_start;
        }
    }
    s[..i].parse().ok().map(|v| (v, i))
}

fn scan_duration_unit(s: &str) -> Option<(&str, usize)> {
    let mut end = 0usize;
    for (i, c) in s.char_indices() {
        if c.is_alphabetic() || c == 'µ' {
            end = i + c.len_utf8();
        } else {
            break;
        }
    }
    (end > 0).then(|| (&s[..end], end))
}

fn duration_unit_ns(unit: &str) -> Option<i64> {
    Some(match unit {
        "ns" | "nsec" | "nanosecond" | "nanoseconds" => 1,
        "us" | "µs" | "μs" | "usec" | "microsecond" | "microseconds" => 1_000,
        "ms" | "msec" | "millisecond" | "milliseconds" => 1_000_000,
        "s" | "sec" | "secs" | "second" | "seconds" => 1_000_000_000,
        "m" | "min" | "mins" | "minute" | "minutes" => 60_000_000_000,
        "h" | "hr" | "hrs" | "hour" | "hours" => 3_600_000_000_000,
        "d" | "day" | "days" => 86_400_000_000_000,
        "w" | "week" | "weeks" => 604_800_000_000_000,
        _ => return None,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    fn time_ns(s: &str) -> i64 {
        match parse_lit(s) {
            Ok(Lit::TimeNs(ns)) => ns,
            other => panic!("{s}: expected TIME literal, got {other:?}"),
        }
    }

    #[test]
    fn duration_literals_accept_shorthand_and_iec_prefixes() {
        assert_eq!(time_ns("3s"), 3_000_000_000);
        assert_eq!(time_ns("+3s"), 3_000_000_000);
        assert_eq!(time_ns("T#3s"), 3_000_000_000);
        assert_eq!(time_ns("TIME#3s"), 3_000_000_000);
        assert_eq!(time_ns("500ms"), 500_000_000);
        assert_eq!(time_ns("1.5s"), 1_500_000_000);
        assert_eq!(time_ns("1h30m"), 5_400_000_000_000);
    }

    #[test]
    fn duration_literals_are_case_insensitive_and_forgiving() {
        assert_eq!(time_ns("3S"), 3_000_000_000);
        assert_eq!(time_ns("500MS"), 500_000_000);
        assert_eq!(time_ns("1h 30m"), 5_400_000_000_000);
        assert_eq!(time_ns("1h_30m"), 5_400_000_000_000);
        assert_eq!(time_ns("2 minutes"), 120_000_000_000);
        assert_eq!(time_ns("3sec"), 3_000_000_000);
        assert_eq!(time_ns("250µs"), 250_000);
        assert_eq!(time_ns("1e2ms"), 100_000_000);
        assert_eq!(time_ns("1w"), 604_800_000_000_000);
        assert_eq!(time_ns("PT3S"), 3_000_000_000);
        assert_eq!(time_ns("PT 3S"), 3_000_000_000);
        assert_eq!(time_ns("T#-3s"), -3_000_000_000);
    }

    #[test]
    fn malformed_duration_errors_name_accepted_formats() {
        let err = parse_lit("3ss").unwrap_err();
        assert!(err.contains("3s"), "{err}");
        assert!(err.contains("500ms"), "{err}");
        assert!(err.contains("1h30m"), "{err}");
    }

    #[test]
    fn oversized_duration_errors_instead_of_overflowing() {
        let err = parse_lit("1e20d1e20d").unwrap_err();
        assert!(err.contains("out of range"), "{err}");
    }
}
