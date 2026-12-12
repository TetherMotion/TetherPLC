//! Home Assistant discovery + high-level binding generation.
//!
//! Shared by `tplc ha …` (CLI) and the `ha_discover` meta-op that the
//! WebUI Devices pane calls.  Discovery reads Home Assistant's REST
//! API (`GET /api/states`) with a long-lived access token and
//! normalizes every entity into the pin/parameter vocabulary the
//! `homeassistant` ST library already understands.
//!
//! Two directions:
//!   * **export** — a PLC signal becomes a new HA entity.  The
//!     generated code publishes the MQTT discovery config (the same
//!     contract `FB_HaBridge`/`FB_HaEntity` use).
//!   * **import** — an existing HA entity is mirrored into a PLC
//!     variable.  This uses channel kind 7, which subscribes to
//!     Home Assistant's MQTT statestream topic
//!     (`homeassistant/<domain>/<object_id>/state`).
//!
//! HTTP is implemented with std only for `http://`; `https://` is
//! delegated to `curl` (if present) so the compiler/toolchain stays
//! free of TLS dependencies.  Home Assistant's default LAN setup is
//! plain HTTP on :8123.

use serde::{Deserialize, Serialize};
use serde_json::Value;
use std::io::{Read, Write};
use std::net::{TcpStream, ToSocketAddrs};
use std::time::Duration;

/// Connection to Home Assistant's REST API.
#[derive(Clone, Debug)]
pub struct HaConn {
    pub url: String,
    pub token: String,
}

/// One normalized Home Assistant entity.
#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct HaEntity {
    pub entity_id: String,
    pub domain: String,
    pub object_id: String,
    pub name: String,
    pub state: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub unit: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub device_class: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub min: Option<f64>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub max: Option<f64>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub step: Option<f64>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub state_class: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub icon: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub precision: Option<i32>,
    /// Select options (select/input_select `options` attribute) or
    /// climate hvac modes (`hvac_modes`), comma-joined.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub options: Option<String>,
    /// Library channel kind for an *export* (new HA entity), if the
    /// domain is supported.
    pub kind: u32,
    /// `plc_to_ha` | `ha_to_plc` | `both`.
    pub direction: String,
    /// True when this domain can be exported as a new entity.
    pub supported: bool,
    /// True when HA commands can drive this domain.
    pub writable: bool,
    /// MQTT statestream topic used by import (channel kind 7).
    pub import_topic: String,
    /// IEC-safe variable name suggestion.
    pub suggested_var: String,
}

/// One binding in a generated program / FBD insertion.
#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct HaBinding {
    pub kind: u32,
    pub obj_id: String,
    pub name: String,
    pub unit: String,
    pub device_class: String,
    pub min: f64,
    pub max: f64,
    pub step: f64,
    pub auto_wr: bool,
    /// Import topic (kind 7); empty otherwise.
    pub topic: String,
    /// PLC variable this binding is wired to.
    pub var: String,
    /// IEC type of `var`.
    pub ty: String,
    /// Full HA entity id (`domain.object_id`); the REST path.
    pub entity_id: String,
    /// HA `state_class` (measurement / total_increasing / ...).
    pub state_class: String,
    /// MDI icon (`mdi:thermometer`).
    pub icon: String,
    /// HA `entity_category` (diagnostic / config).
    pub entity_category: String,
    /// `suggested_display_precision`; < 0 = omit.
    pub precision: i32,
    /// `plc_to_ha` | `ha_to_plc` | `both`.
    pub direction: String,
    /// Kind 8 select options / kind 11 hvac modes, comma-separated.
    #[serde(default)]
    pub opts: String,
    /// Kind 11 climate: HA `temperature_unit` — 'C' or 'F'; empty =
    /// HA system default.  MQTT discovery only (REST entities adopt
    /// the unit of the entity they address).
    #[serde(default)]
    pub temp_unit: String,
    /// Optional secondary PLC variable — kind 11 climate: the current
    /// temperature input (always plc_to_ha regardless of the primary
    /// direction; the target temperature is the primary `var`).
    /// Empty = unused.
    #[serde(default)]
    pub var2: String,
    /// IEC type of `var2`.
    #[serde(default)]
    pub ty2: String,
}

/// MQTT broker/device settings shared by every generated channel.
#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct HaBroker {
    pub dev: String,
    pub host: String,
    pub port: u16,
    pub user: String,
    pub pass: String,
    pub mqtt_ver: u32,
    pub transport: u32,
    pub use_tls: bool,
    pub insecure: bool,
    pub ca: String,
    pub cert: String,
    pub key: String,
    /// Scan time in seconds.
    pub cycle: f64,
    /// Transport: `auto` (MQTT first, REST fallback), `mqtt`, `api`.
    pub link: String,
    /// Home Assistant base URL for the REST transport.
    pub ha_url: String,
    /// Long-lived token for the REST transport ('' = supply at runtime).
    pub ha_token: String,
}

impl Default for HaBroker {
    fn default() -> Self {
        Self {
            dev: "tplc".into(),
            host: "homeassistant.local".into(),
            port: 1883,
            user: String::new(),
            pass: String::new(),
            mqtt_ver: 5,
            transport: 0,
            use_tls: false,
            insecure: false,
            ca: String::new(),
            cert: String::new(),
            key: String::new(),
            cycle: 0.1,
            link: "auto".into(),
            ha_url: String::new(),
            ha_token: String::new(),
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct MqttUrlParts {
    pub host: String,
    pub port: u16,
    pub user: String,
    pub pass: String,
    pub has_auth: bool,
    pub transport: u32,
    pub use_tls: bool,
}

fn hex_val(b: u8) -> Option<u8> {
    match b {
        b'0'..=b'9' => Some(b - b'0'),
        b'a'..=b'f' => Some(b - b'a' + 10),
        b'A'..=b'F' => Some(b - b'A' + 10),
        _ => None,
    }
}

fn pct_decode(s: &str) -> String {
    let b = s.as_bytes();
    let mut out = Vec::with_capacity(b.len());
    let mut i = 0;
    while i < b.len() {
        if b[i] == b'%' && i + 2 < b.len() {
            if let (Some(h), Some(l)) = (hex_val(b[i + 1]), hex_val(b[i + 2])) {
                out.push((h << 4) | l);
                i += 3;
                continue;
            }
        }
        out.push(b[i]);
        i += 1;
    }
    String::from_utf8_lossy(&out).into_owned()
}

pub fn parse_mqtt_url(input: &str) -> Result<MqttUrlParts, String> {
    let raw = input.trim();
    if raw.is_empty() {
        return Err("MQTT URL is empty".into());
    }
    if raw.chars().any(char::is_whitespace) {
        return Err("MQTT URL must not contain whitespace".into());
    }
    let (scheme, rest) = match raw.split_once("://") {
        Some((s, r)) => (s.to_ascii_lowercase(), r),
        None => ("mqtt".into(), raw),
    };
    if rest.is_empty() {
        return Err("MQTT URL has no host".into());
    }
    let (transport, use_tls, default_port) = match scheme.as_str() {
        "mqtt" | "tcp" => (1, false, 1883),
        "mqtts" | "ssl" => (2, true, 8883),
        "ws" | "http" => (3, false, 80),
        "wss" | "https" => (4, true, 443),
        _ => return Err(format!("unsupported MQTT URL scheme `{scheme}`")),
    };
    let rest = rest.split('#').next().unwrap_or("");
    let split = rest.find(|c| c == '/' || c == '?').unwrap_or(rest.len());
    let authority = &rest[..split];
    let suffix = &rest[split..];
    if authority.is_empty() {
        return Err("MQTT URL has no host".into());
    }

    let (userinfo, hostport) = match authority.rsplit_once('@') {
        Some((u, h)) => (Some(u), h),
        None => (None, authority),
    };
    if hostport.is_empty() {
        return Err("MQTT URL has no host".into());
    }
    let (user, pass, has_auth) = match userinfo {
        Some(u) => {
            let (user, pass) = match u.split_once(':') {
                Some((a, b)) => (a, b),
                None => (u, ""),
            };
            (pct_decode(user), pct_decode(pass), true)
        }
        None => (String::new(), String::new(), false),
    };

    let (host, port) = if hostport.starts_with('[') {
        let end = hostport
            .find(']')
            .ok_or_else(|| "malformed IPv6 MQTT URL (missing ])".to_string())?;
        let host = &hostport[..=end];
        let tail = &hostport[end + 1..];
        let port = if tail.is_empty() {
            default_port
        } else {
            let p = tail
                .strip_prefix(':')
                .ok_or_else(|| "malformed IPv6 MQTT URL authority".to_string())?;
            p.parse::<u16>()
                .map_err(|_| format!("invalid MQTT port `{p}`"))?
        };
        (host.to_string(), port)
    } else {
        if hostport.matches(':').count() > 1 {
            return Err("IPv6 MQTT hosts must use [addr] notation".into());
        }
        match hostport.rsplit_once(':') {
            Some((h, p)) => {
                if h.is_empty() {
                    return Err("MQTT URL has no host".into());
                }
                if p.is_empty() {
                    return Err("MQTT URL has an empty port".into());
                }
                (
                    h.to_string(),
                    p.parse::<u16>()
                        .map_err(|_| format!("invalid MQTT port `{p}`"))?,
                )
            }
            None => (hostport.to_string(), default_port),
        }
    };
    if port == 0 {
        return Err("MQTT port must be 1..65535".into());
    }

    let mut path = suffix;
    if path == "/" {
        path = "";
    }
    let mut owned_path;
    if path.starts_with('?') {
        owned_path = String::with_capacity(path.len() + 1);
        owned_path.push('/');
        owned_path.push_str(path);
        path = &owned_path;
    }
    let host = if transport == 3 || transport == 4 {
        format!("{host}{path}")
    } else {
        host
    };
    Ok(MqttUrlParts {
        host,
        port,
        user,
        pass,
        has_auth,
        transport,
        use_tls,
    })
}

pub fn apply_mqtt_url(broker: &mut HaBroker, input: &str) -> Result<(), String> {
    let p = parse_mqtt_url(input)?;
    broker.host = p.host;
    broker.port = p.port;
    broker.transport = p.transport;
    broker.use_tls = p.use_tls;
    if p.has_auth {
        broker.user = p.user;
        broker.pass = p.pass;
    }
    Ok(())
}

/* ------------------------------------------------------------------ */
/* discovery                                                           */
/* ------------------------------------------------------------------ */

/// Fetch and normalize every entity from Home Assistant.
pub fn fetch_entities(conn: &HaConn) -> Result<Vec<HaEntity>, String> {
    if conn.token.contains('\n') || conn.token.contains('\r') {
        return Err("token must not contain newlines".into());
    }
    let base = conn.url.trim_end_matches('/');
    let (code, body) = http_get(&format!("{base}/api/states"), &conn.token)?;
    if code == 401 || code == 403 {
        return Err(
            "Home Assistant rejected the token (HTTP 401/403) — create a long-lived access \
             token under Profile → Security → Long-lived access tokens"
                .into(),
        );
    }
    if !(200..300).contains(&code) {
        return Err(format!(
            "Home Assistant API returned HTTP {code}: {}",
            snippet(&body)
        ));
    }
    let vals: Vec<Value> =
        serde_json::from_slice(&body).map_err(|e| format!("bad /api/states JSON: {e}"))?;
    Ok(vals.iter().filter_map(entity_from_value).collect())
}

/// Lightweight REST probe — `GET /api/config` validates reachability
/// *and* the token without pulling the full `/api/states` payload.
/// Always returns a result object; transport failures are reported as
/// `connected:false` with the error in `detail`.
pub fn probe_api(conn: &HaConn) -> serde_json::Value {
    let t0 = std::time::Instant::now();
    let fail = |detail: String| {
        serde_json::json!({
            "connected": false,
            "detail": detail,
            "elapsed_ms": t0.elapsed().as_millis() as u64,
        })
    };
    if conn.token.contains('\n') || conn.token.contains('\r') {
        return fail("token must not contain newlines".into());
    }
    let base = conn.url.trim().trim_end_matches('/');
    if base.is_empty() {
        return fail("no URL configured".into());
    }
    match http_get(&format!("{base}/api/config"), &conn.token) {
        Ok((code, body)) if (200..300).contains(&code) => {
            let location = serde_json::from_slice::<Value>(&body)
                .ok()
                .and_then(|v| {
                    v.get("location_name")
                        .and_then(|x| x.as_str())
                        .map(str::to_string)
                })
                .unwrap_or_default();
            serde_json::json!({
                "connected": true,
                "detail": if location.is_empty() {
                    "API reachable".to_string()
                } else {
                    format!("{location} · HTTP {code}")
                },
                "http": code,
                "elapsed_ms": t0.elapsed().as_millis() as u64,
            })
        }
        Ok((code @ (401 | 403), _)) => fail(format!(
            "token rejected (HTTP {code}) — check the long-lived access token"
        )),
        Ok((code, body)) => fail(format!("HTTP {code}: {}", snippet(&body))),
        Err(e) => fail(e),
    }
}

fn snippet(b: &[u8]) -> String {
    let s = String::from_utf8_lossy(b);
    let s = s.trim();
    if s.len() > 200 {
        format!("{}…", &s[..200])
    } else {
        s.to_string()
    }
}

fn entity_from_value(v: &Value) -> Option<HaEntity> {
    let entity_id = v.get("entity_id")?.as_str()?.to_string();
    let (domain, object_id) = entity_id.split_once('.')?;
    let domain = domain.to_string();
    let object_id = object_id.to_string();
    let attrs = v.get("attributes");
    let a_str = |k: &str| {
        attrs
            .and_then(|a| a.get(k))
            .and_then(|x| x.as_str())
            .map(str::to_string)
    };
    let a_num = |k: &str| {
        attrs.and_then(|a| a.get(k)).and_then(|x| {
            x.as_f64()
                .or_else(|| x.as_str().and_then(|s| s.parse::<f64>().ok()))
        })
    };
    let state = v
        .get("state")
        .and_then(|s| s.as_str())
        .unwrap_or("")
        .to_string();
    let (kind, direction, supported) = match kind_for_domain(&domain) {
        Some((k, d)) => (k, d, true),
        None => (0, "plc_to_ha", false),
    };
    let writable = matches!(kind, 2 | 3 | 4 | 5 | 8 | 9 | 10 | 11);
    let precision = a_num("suggested_display_precision").map(|v| v as i32);
    // select/input_select carry `options`, climate `hvac_modes` —
    // both are string arrays in the REST attributes.
    let options = attrs
        .and_then(|a| a.get("options").or_else(|| a.get("hvac_modes")))
        .and_then(|x| x.as_array())
        .map(|arr| {
            arr.iter()
                .filter_map(|v| v.as_str())
                .collect::<Vec<_>>()
                .join(",")
        })
        .filter(|s| !s.is_empty());
    Some(HaEntity {
        import_topic: format!("homeassistant/{domain}/{object_id}/state"),
        name: a_str("friendly_name").unwrap_or_else(|| humanize(&object_id)),
        unit: a_str("unit_of_measurement"),
        device_class: a_str("device_class"),
        // number uses min/max/step; climate carries the same range as
        // min_temp/max_temp/target_temp_step — either feeds the
        // discovery bounds on re-export
        min: a_num("min").or_else(|| a_num("min_temp")),
        max: a_num("max").or_else(|| a_num("max_temp")),
        step: a_num("step")
            .or_else(|| a_num("target_temp_step"))
            .or_else(|| a_num("temp_step")),
        state_class: a_str("state_class"),
        icon: a_str("icon"),
        precision,
        options,
        kind,
        direction: direction.to_string(),
        supported,
        writable,
        suggested_var: ident_from(&object_id),
        domain,
        object_id,
        entity_id,
        state,
    })
}

/// Domain → (channel kind, direction).  Kinds mirror `ha_bridge.st`.
pub fn kind_for_domain(domain: &str) -> Option<(u32, &'static str)> {
    match domain {
        "sensor" => Some((0, "plc_to_ha")),
        "binary_sensor" => Some((1, "plc_to_ha")),
        "switch" | "input_boolean" | "fan" | "siren" | "humidifier" => Some((2, "both")),
        "number" | "input_number" => Some((3, "both")),
        "button" | "input_button" => Some((4, "ha_to_plc")),
        "text" | "input_text" => Some((5, "both")),
        "event" => Some((6, "ha_to_plc")),
        "select" | "input_select" => Some((8, "both")),
        "light" => Some((9, "both")),
        "cover" => Some((10, "both")),
        "climate" => Some((11, "both")),
        _ => None,
    }
}

pub fn direction_for_kind(kind: u32) -> &'static str {
    match kind {
        0 | 1 => "plc_to_ha",
        4 | 6 | 7 => "ha_to_plc",
        _ => "both",
    }
}

/// Default HA domain (component) for an export channel kind.
pub fn domain_for_kind(kind: u32) -> &'static str {
    match kind {
        0 => "sensor",
        1 => "binary_sensor",
        2 => "switch",
        3 => "number",
        4 => "button",
        5 => "text",
        6 => "event",
        8 => "select",
        9 => "light",
        10 => "cover",
        11 => "climate",
        _ => "sensor",
    }
}

/// Default PLC type for a binding kind/domain.
pub fn ty_for(kind: u32, domain: &str) -> &'static str {
    match kind {
        1 | 2 | 4 => "BOOL",
        5 | 8 => "STRING[63]",
        7 => match domain {
            "binary_sensor" | "switch" | "light" | "input_boolean" | "fan" | "cover" | "event"
            | "button" | "input_button" => "BOOL",
            "text" | "input_text" | "select" | "input_select" => "STRING[63]",
            _ => "LREAL",
        },
        _ => "LREAL",
    }
}

/* ------------------------------------------------------------------ */
/* bindings                                                            */
/* ------------------------------------------------------------------ */

/// Build an import binding (existing HA entity → PLC variable).
pub fn import_binding(e: &HaEntity, var: Option<&str>) -> HaBinding {
    HaBinding {
        kind: 7,
        obj_id: truncate(&e.object_id, 31),
        name: truncate(&e.name, 31),
        unit: truncate(e.unit.as_deref().unwrap_or(""), 15),
        device_class: truncate(e.device_class.as_deref().unwrap_or(""), 31),
        min: 0.0,
        max: 0.0,
        step: 0.0,
        auto_wr: false,
        topic: truncate(&e.import_topic, 127),
        var: var
            .map(pin_name)
            .filter(|s| !s.is_empty())
            .unwrap_or_else(|| e.suggested_var.clone()),
        ty: ty_for(7, &e.domain).to_string(),
        entity_id: e.entity_id.clone(),
        state_class: e.state_class.clone().unwrap_or_default(),
        icon: e.icon.clone().unwrap_or_default(),
        entity_category: String::new(),
        precision: e.precision.unwrap_or(-1),
        direction: "ha_to_plc".into(),
        opts: String::new(),
        temp_unit: String::new(),
        var2: String::new(),
        ty2: String::new(),
    }
}

/// Build an export binding (PLC signal → new HA entity).
pub fn export_binding(e: &HaEntity, var: Option<&str>) -> Result<HaBinding, String> {
    if !e.supported {
        return Err(format!(
            "domain `{}` has no export channel kind (supported: sensor, binary_sensor, \
             switch, number, button, text, event, select, light, cover, climate)",
            e.domain
        ));
    }
    Ok(HaBinding {
        kind: e.kind,
        obj_id: truncate(&e.object_id, 31),
        name: truncate(&e.name, 31),
        unit: truncate(e.unit.as_deref().unwrap_or(""), 15),
        device_class: truncate(e.device_class.as_deref().unwrap_or(""), 31),
        min: e.min.unwrap_or(0.0),
        max: e.max.unwrap_or(0.0),
        step: e.step.unwrap_or(0.0),
        auto_wr: matches!(e.kind, 2 | 3 | 5 | 8 | 9 | 10 | 11),
        topic: String::new(),
        var: var
            .map(pin_name)
            .filter(|s| !s.is_empty())
            .unwrap_or_else(|| e.suggested_var.clone()),
        ty: ty_for(e.kind, &e.domain).to_string(),
        entity_id: format!("{}.{}", e.domain, e.object_id),
        state_class: e.state_class.clone().unwrap_or_default(),
        icon: e.icon.clone().unwrap_or_default(),
        entity_category: String::new(),
        precision: e.precision.unwrap_or(-1),
        direction: direction_for_kind(e.kind).into(),
        opts: truncate(e.options.as_deref().unwrap_or(""), 127),
        temp_unit: String::new(),
        var2: String::new(),
        ty2: String::new(),
    })
}

/// Build an export binding from an explicit PLC signal description.
pub fn signal_binding(
    var: &str,
    ty: Option<&str>,
    kind: Option<u32>,
    name: Option<&str>,
    obj_id: Option<&str>,
    unit: Option<&str>,
    device_class: Option<&str>,
    min: Option<f64>,
    max: Option<f64>,
    step: Option<f64>,
    state_class: Option<&str>,
    icon: Option<&str>,
    entity_category: Option<&str>,
    precision: Option<i32>,
) -> Result<HaBinding, String> {
    // A signal may be written `Main.PV` on the CLI; the generated
    // FUNCTION_BLOCK pin must be a plain identifier, so keep the last
    // path segment.
    let var = pin_name(var);
    if var.is_empty() {
        return Err("signal needs a PLC variable name".into());
    }
    let ty = ty.unwrap_or("");
    let kind = kind.unwrap_or_else(|| {
        if ty.eq_ignore_ascii_case("BOOL") {
            1
        } else if ty.to_ascii_uppercase().starts_with("STRING") {
            5
        } else {
            0
        }
    });
    if kind > 11 || kind == 7 {
        return Err(format!("kind {kind} is not an export kind (0..6, 8..11)"));
    }
    let stem = var.as_str();
    let obj = obj_id
        .map(str::to_string)
        .filter(|s| !s.is_empty())
        .unwrap_or_else(|| obj_id_from_var(stem));
    Ok(HaBinding {
        kind,
        obj_id: truncate(&obj, 31),
        name: truncate(
            &name
                .map(str::to_string)
                .filter(|s| !s.is_empty())
                .unwrap_or_else(|| humanize(stem)),
            31,
        ),
        unit: truncate(unit.unwrap_or(""), 15),
        device_class: truncate(device_class.unwrap_or(""), 31),
        min: min.unwrap_or(0.0),
        max: max.unwrap_or(0.0),
        step: step.unwrap_or(0.0),
        auto_wr: matches!(kind, 2 | 3 | 5 | 8 | 9 | 10 | 11),
        topic: String::new(),
        var: var.to_string(),
        ty: if ty.is_empty() {
            ty_for(kind, "").to_string()
        } else {
            ty.to_string()
        },
        entity_id: format!("{}.{}", domain_for_kind(kind), obj),
        state_class: truncate(state_class.unwrap_or(""), 31),
        icon: truncate(icon.unwrap_or(""), 31),
        entity_category: truncate(entity_category.unwrap_or(""), 15),
        precision: precision.unwrap_or(-1),
        direction: direction_for_kind(kind).into(),
        opts: String::new(),
        temp_unit: String::new(),
        var2: String::new(),
        ty2: String::new(),
    })
}

/// PLC-side struct field carrying a binding's primary signal in the
/// PLC→HA direction: select text, light brightness/cover position,
/// climate target temperature (the current temperature is the
/// secondary `var2` input on `Value`).
fn in_field(kind: u32) -> &'static str {
    match kind {
        1 | 2 => "BVal",
        5 | 8 => "Txt",
        11 => "Value2",
        _ => "Value",
    }
}

/// Readback field for the primary signal — `Out*` on the entity/sync
/// blocks, plain on the bridge CHAN struct.
fn out_field(kind: u32, ty: &str, entity: bool) -> &'static str {
    match kind {
        1 | 2 | 4 => {
            if entity {
                "OutBVal"
            } else {
                "BVal"
            }
        }
        5 | 6 | 8 => {
            if entity {
                "OutTxt"
            } else {
                "Txt"
            }
        }
        11 => {
            if entity {
                "OutValue2"
            } else {
                "Value2"
            }
        }
        7 => {
            if ty == "BOOL" {
                if entity {
                    "OutBVal"
                } else {
                    "BVal"
                }
            } else if ty.to_ascii_uppercase().starts_with("STRING") {
                if entity {
                    "OutTxt"
                } else {
                    "Txt"
                }
            } else if entity {
                "OutValue"
            } else {
                "Value"
            }
        }
        _ => {
            if entity {
                "OutValue"
            } else {
                "Value"
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* ST generation                                                       */
/* ------------------------------------------------------------------ */

fn st_str(s: &str) -> String {
    let mut o = String::with_capacity(s.len() + 2);
    o.push('\'');
    for c in s.chars() {
        if c == '\'' {
            o.push('\'');
        } else if c == '\n' || c == '\r' {
            o.push(' ');
        } else {
            o.push(c);
        }
    }
    o.push('\'');
    o
}

fn fmt_real(v: f64) -> String {
    if v == v.trunc() && v.abs() < 1e15 {
        format!("{v:.1}")
    } else {
        format!("{v}")
    }
}

fn fmt_time_ms(secs: f64) -> String {
    let ms = (secs * 1000.0).round().max(10.0) as u64;
    format!("T#{ms}ms")
}

fn ha_endpoint(url: &str) -> (String, u16) {
    match parse_url(url) {
        Ok((_scheme, host, port, _path)) => (host, port),
        Err(_) => ("homeassistant.local".into(), 8123),
    }
}

/// REST / auto transport: one `FB_HaApiEntity` (api) or `FB_HaSync`
/// (auto) per binding.  Kept separate from the MQTT renderer because
/// the REST blocks carry entity ids + readout metadata and use
/// change-detected service/state pulses instead of CHAN[] config.
fn render_transport_st(fb_name: &str, bindings: &[HaBinding], broker: &HaBroker) -> String {
    let api_only = broker.link == "api";
    let blk = if api_only {
        "FB_HaApiEntity"
    } else {
        "FB_HaSync"
    };
    let prefix = if api_only { "api" } else { "sync" };
    let (host, port) = ha_endpoint(&broker.ha_url);
    let mut o = String::new();
    o.push_str("// Generated by `tplc ha add` / the WebUI Home Assistant wizard.\n");
    o.push_str(&format!(
        "// Transport: {} — one {} per binding.\n//\n",
        if api_only {
            "REST (http://)"
        } else {
            "auto (MQTT first, REST fallback)"
        },
        blk
    ));
    o.push_str("// Build the libraries once:\n");
    if api_only {
        o.push_str("//   tplcc build --library --name HaApi libraries/homeassistant/ha_api.st -o ha_api.tplc\n");
    } else {
        o.push_str("//   tplcc build --library --name HaBridge libraries/homeassistant/ha_bridge.st -o ha_bridge.tplc\n");
        o.push_str("//   tplcc build --library --name HaEntity libraries/homeassistant/ha_entity.st --lib ha_bridge.tplc -o ha_entity.tplc\n");
        o.push_str("//   tplcc build --library --name HaApi libraries/homeassistant/ha_api.st -o ha_api.tplc\n");
        o.push_str("//   tplcc build --library --name HaSync libraries/homeassistant/ha_sync.st --lib ha_entity.tplc --lib ha_api.tplc -o ha_sync.tplc\n");
    }
    o.push_str(&format!(
        "// then: tplcc build --library --name {fb_name} <this file> --lib ha_{}.tplc -o ha_generated.tplc\n\n",
        if api_only { "api" } else { "sync" }
    ));
    if broker.ha_url.starts_with("https://") {
        o.push_str(
            "// NOTE: FB_HaApi speaks http:// only — use MQTT or a TLS proxy for https.\n\n",
        );
    }
    o.push_str(&format!("FUNCTION_BLOCK {fb_name}\n"));

    let inputs: Vec<&HaBinding> = bindings
        .iter()
        .filter(|b| b.direction == "plc_to_ha" || b.direction == "both")
        .collect();
    let outputs: Vec<&HaBinding> = bindings
        .iter()
        .filter(|b| b.direction == "ha_to_plc" || b.direction == "both")
        .collect();
    if !inputs.is_empty() {
        o.push_str("VAR_INPUT\n");
        for b in &inputs {
            o.push_str(&format!("    {} : {};\n", b.var, b.ty));
        }
        o.push_str("END_VAR\n");
    }
    // climate's secondary current-temperature input exists whenever
    // set — it is plc_to_ha even for a ha_to_plc primary.  IEC allows
    // repeated VAR_INPUT blocks, so no merge gymnastics are needed.
    let var2s: Vec<&HaBinding> = bindings
        .iter()
        .filter(|b| b.kind == 11 && !b.var2.is_empty())
        .collect();
    if !var2s.is_empty() {
        o.push_str("VAR_INPUT\n");
        for b in &var2s {
            o.push_str(&format!(
                "    {} : {};\n",
                b.var2,
                if b.ty2.is_empty() { "LREAL" } else { &b.ty2 }
            ));
        }
        o.push_str("END_VAR\n");
    }
    o.push_str("VAR_OUTPUT\n");
    o.push_str("    Connected : BOOL;\n");
    for b in &outputs {
        let name = if b.direction == "both" {
            format!("{}_State", b.var)
        } else {
            b.var.clone()
        };
        o.push_str(&format!("    {} : {};\n", name, b.ty));
    }
    o.push_str("END_VAR\n");
    o.push_str("VAR\n");
    for k in 1..=bindings.len() {
        o.push_str(&format!("    {prefix}{k} : {blk};\n"));
    }
    o.push_str("    init : BOOL;\n");
    for (i, b) in bindings.iter().enumerate() {
        if b.direction == "plc_to_ha" || b.direction == "both" {
            o.push_str(&format!("    last{} : {};\n", i + 1, b.ty));
        }
    }
    o.push_str("END_VAR\n");

    // ---- one-shot config ----
    o.push_str("    IF NOT init THEN\n");
    for (i, b) in bindings.iter().enumerate() {
        let inst = format!("{prefix}{}", i + 1);
        let ind = "        ";
        o.push_str(&format!("{ind}{inst}.Execute := TRUE;\n"));
        if api_only {
            o.push_str(&format!(
                "{ind}{inst}.Cycle := {};\n",
                fmt_time_ms(broker.cycle)
            ));
            o.push_str(&format!("{ind}{inst}.Timeout := T#5s;\n"));
            o.push_str(&format!("{ind}{inst}.Host := {};\n", st_str(&host)));
            o.push_str(&format!("{ind}{inst}.Port := {port};\n"));
            if broker.ha_token.is_empty() {
                o.push_str(&format!(
                    "{ind}// {inst}.Token := ''; supply a long-lived token at runtime\n"
                ));
            } else {
                o.push_str(&format!(
                    "{ind}{inst}.Token := {};\n",
                    st_str(&broker.ha_token)
                ));
            }
            o.push_str(&format!(
                "{ind}{inst}.Entity := {};\n",
                st_str(&b.entity_id)
            ));
            o.push_str(&format!("{ind}{inst}.Kind := {};\n", b.kind));
            o.push_str(&format!("{ind}{inst}.Unit := {};\n", st_str(&b.unit)));
            o.push_str(&format!(
                "{ind}{inst}.DevCls := {};\n",
                st_str(&b.device_class)
            ));
            o.push_str(&format!(
                "{ind}{inst}.StatCls := {};\n",
                st_str(&b.state_class)
            ));
            o.push_str(&format!("{ind}{inst}.Icon := {};\n", st_str(&b.icon)));
            o.push_str(&format!("{ind}{inst}.Prec := {};\n", b.precision));
        } else {
            o.push_str(&format!(
                "{ind}{inst}.CycleTime := {};\n",
                fmt_real(broker.cycle)
            ));
            o.push_str(&format!("{ind}{inst}.Dev := {};\n", st_str(&broker.dev)));
            o.push_str(&format!("{ind}{inst}.Host := {};\n", st_str(&broker.host)));
            o.push_str(&format!("{ind}{inst}.Port := {};\n", broker.port));
            o.push_str(&format!("{ind}{inst}.User := {};\n", st_str(&broker.user)));
            o.push_str(&format!("{ind}{inst}.Pass := {};\n", st_str(&broker.pass)));
            o.push_str(&format!("{ind}{inst}.MqttVer := {};\n", broker.mqtt_ver));
            o.push_str(&format!("{ind}{inst}.Transport := {};\n", broker.transport));
            if broker.use_tls {
                o.push_str(&format!("{ind}{inst}.UseTls := TRUE;\n"));
            }
            if broker.insecure {
                o.push_str(&format!("{ind}{inst}.TlsInsecure := TRUE;\n"));
            }
            o.push_str(&format!("{ind}{inst}.HbS := 30;\n"));
            o.push_str(&format!("{ind}{inst}.Link := 0;\n"));
            o.push_str(&format!("{ind}{inst}.HaHost := {};\n", st_str(&host)));
            o.push_str(&format!("{ind}{inst}.HaPort := {port};\n"));
            if broker.ha_token.is_empty() {
                o.push_str(&format!(
                    "{ind}// {inst}.HaToken := ''; supply a long-lived token at runtime\n"
                ));
            } else {
                o.push_str(&format!(
                    "{ind}{inst}.HaToken := {};\n",
                    st_str(&broker.ha_token)
                ));
            }
            o.push_str(&format!(
                "{ind}{inst}.HaCycle := {};\n",
                fmt_time_ms(broker.cycle)
            ));
            o.push_str(&format!("{ind}{inst}.En := TRUE;\n"));
            o.push_str(&format!("{ind}{inst}.Kind := {};\n", b.kind));
            o.push_str(&format!("{ind}{inst}.ObjId := {};\n", st_str(&b.obj_id)));
            o.push_str(&format!(
                "{ind}{inst}.EntityId := {};\n",
                st_str(&b.entity_id)
            ));
            if !b.topic.is_empty() {
                o.push_str(&format!("{ind}{inst}.Topic := {};\n", st_str(&b.topic)));
            }
            o.push_str(&format!("{ind}{inst}.Name := {};\n", st_str(&b.name)));
            o.push_str(&format!("{ind}{inst}.Unit := {};\n", st_str(&b.unit)));
            o.push_str(&format!(
                "{ind}{inst}.DevCls := {};\n",
                st_str(&b.device_class)
            ));
            o.push_str(&format!(
                "{ind}{inst}.StatCls := {};\n",
                st_str(&b.state_class)
            ));
            o.push_str(&format!("{ind}{inst}.Icon := {};\n", st_str(&b.icon)));
            o.push_str(&format!("{ind}{inst}.Prec := {};\n", b.precision));
            if b.min != 0.0 || b.max != 0.0 {
                o.push_str(&format!("{ind}{inst}.MinV := {};\n", fmt_real(b.min)));
                o.push_str(&format!("{ind}{inst}.MaxV := {};\n", fmt_real(b.max)));
            }
            if b.step != 0.0 {
                o.push_str(&format!("{ind}{inst}.StepV := {};\n", fmt_real(b.step)));
            }
            if !b.opts.is_empty() {
                o.push_str(&format!("{ind}{inst}.Opts := {};\n", st_str(&b.opts)));
            }
            if b.kind == 11 && !b.temp_unit.is_empty() {
                // FB_HaSync only — the api path adopts the existing
                // entity's unit and has no temperature_unit concept
                o.push_str(&format!(
                    "{ind}{inst}.TempUnit := {};\n",
                    st_str(&b.temp_unit)
                ));
            }
            if b.kind == 11 {
                let modes = if b.opts.is_empty() {
                    "off,heat,auto"
                } else {
                    b.opts.as_str()
                };
                let first = modes.split(',').next().unwrap_or("off").trim();
                o.push_str(&format!("{ind}{inst}.Txt := {};\n", st_str(first)));
            }
            if b.auto_wr {
                o.push_str(&format!("{ind}{inst}.AutoWr := TRUE;\n"));
            }
        }
    }
    o.push_str("        init := TRUE;\n");
    o.push_str("    END_IF;\n");

    // ---- per-scan values / change pulses ----
    for (i, b) in bindings.iter().enumerate() {
        let inst = format!("{prefix}{}", i + 1);
        if b.direction == "plc_to_ha" || b.direction == "both" {
            let field = in_field(b.kind);
            o.push_str(&format!("    {inst}.{field} := {};\n", b.var));
            if b.kind == 9 {
                // brightness implies on/off — the REST write pulses
                // are best-effort either way, but the MQTT side of a
                // sync block publishes a coherent light
                o.push_str(&format!("    {inst}.BVal := {} > 0.5;\n", b.var));
            }
            if b.kind == 11 && !b.var2.is_empty() {
                o.push_str(&format!("    {inst}.Value := {};\n", b.var2));
            }
            let pulse = if api_only && matches!(b.kind, 2 | 3 | 5) {
                "Command"
            } else {
                "Write"
            };
            o.push_str(&format!(
                "    IF {} <> last{} THEN\n        {inst}.{pulse} := TRUE;\n        last{} := {};\n    ELSE\n        {inst}.{pulse} := FALSE;\n    END_IF;\n",
                b.var,
                i + 1,
                i + 1,
                b.var
            ));
        }
        if b.direction == "ha_to_plc" || b.direction == "both" {
            let name = if b.direction == "both" {
                format!("{}_State", b.var)
            } else {
                b.var.clone()
            };
            let src = match b.kind {
                4 => format!("{inst}.OutBVal"),
                6 => format!("{inst}.OutTxt"),
                _ => format!("{inst}.{}", out_field(b.kind, &b.ty, true)),
            };
            o.push_str(&format!("    {} := {};\n", name, src));
        }
    }
    for k in 1..=bindings.len() {
        o.push_str(&format!("    {prefix}{k}();\n"));
    }
    let conn = (1..=bindings.len())
        .map(|k| format!("{prefix}{k}.Connected"))
        .collect::<Vec<_>>()
        .join(" AND ");
    o.push_str(&format!("    Connected := {conn};\n"));
    o.push_str("END_FUNCTION_BLOCK\n");
    o
}

/// Render a reusable `FUNCTION_BLOCK` for the given bindings.
///
/// One binding → `FB_HaEntity`; several → `FB_HaBridge` instances with
/// pre-filled `CHAN[]` entries (16 channels each, `br1..brN`).
pub fn render_st(fb_name: &str, bindings: &[HaBinding], broker: &HaBroker) -> String {
    if bindings.is_empty() {
        return "// no Home Assistant bindings\n".into();
    }
    if broker.link == "api" || broker.link == "auto" {
        return render_transport_st(fb_name, bindings, broker);
    }
    let mut o = String::new();
    o.push_str("// Generated by `tplc ha add` / the WebUI Home Assistant wizard.\n");
    o.push_str("// One binding → FB_HaEntity; several → one FB_HaBridge (single MQTT link).\n");
    o.push_str("//\n");
    o.push_str("// Build the libraries once:\n");
    o.push_str("//   tplcc build --library --name HaBridge libraries/homeassistant/ha_bridge.st -o ha_bridge.tplc\n");
    o.push_str(
        "//   tplcc build --library --name HaEntity libraries/homeassistant/ha_entity.st \\\n",
    );
    o.push_str("//       --lib ha_bridge.tplc -o ha_entity.tplc\n");
    o.push_str(&format!(
        "// then: tplcc build --library --name {fb_name} <this file> \\\n\
         //       --lib ha_bridge.tplc --lib ha_entity.tplc -o ha_generated.tplc\n\
         // (or paste the FUNCTION_BLOCK into a project source and instantiate it)\n\n"
    ));
    o.push_str(&format!("FUNCTION_BLOCK {fb_name}\n"));

    let single = bindings.len() == 1;
    // FB_HaBridge hosts 16 channels; larger selections fan out over
    // br1..brN (still one FUNCTION_BLOCK, one broker each).
    let nbridges = if single {
        1
    } else {
        (bindings.len() + 15) / 16
    };
    let engines: Vec<String> = if single {
        vec!["ha".into()]
    } else {
        (1..=nbridges).map(|k| format!("br{k}")).collect()
    };
    let chan_of = |i: usize| -> String {
        if single {
            "ha".into()
        } else {
            format!("br{}.CHAN[{}]", i / 16 + 1, i % 16 + 1)
        }
    };

    // ---- interface ----
    let inputs: Vec<&HaBinding> = bindings
        .iter()
        .filter(|b| b.direction == "plc_to_ha" || b.direction == "both")
        .collect();
    let outputs: Vec<&HaBinding> = bindings
        .iter()
        .filter(|b| b.direction == "ha_to_plc" || b.direction == "both")
        .collect();
    if !inputs.is_empty() {
        o.push_str("VAR_INPUT\n");
        for b in &inputs {
            o.push_str(&format!("    {} : {};\n", b.var, b.ty));
        }
        o.push_str("END_VAR\n");
    }
    // climate's secondary current-temperature input exists whenever
    // set — it is plc_to_ha even for a ha_to_plc primary.  IEC allows
    // repeated VAR_INPUT blocks, so no merge gymnastics are needed.
    let var2s: Vec<&HaBinding> = bindings
        .iter()
        .filter(|b| b.kind == 11 && !b.var2.is_empty())
        .collect();
    if !var2s.is_empty() {
        o.push_str("VAR_INPUT\n");
        for b in &var2s {
            o.push_str(&format!(
                "    {} : {};\n",
                b.var2,
                if b.ty2.is_empty() { "LREAL" } else { &b.ty2 }
            ));
        }
        o.push_str("END_VAR\n");
    }
    o.push_str("VAR_OUTPUT\n");
    o.push_str("    Connected : BOOL;\n");
    for b in &outputs {
        let name = if b.direction == "both" {
            format!("{}_State", b.var)
        } else {
            b.var.clone()
        };
        o.push_str(&format!("    {} : {};\n", name, b.ty));
    }
    o.push_str("END_VAR\n");
    o.push_str("VAR\n");
    if single {
        o.push_str("    ha : FB_HaEntity;\n");
    } else {
        for k in 1..=nbridges {
            o.push_str(&format!("    br{k} : FB_HaBridge;\n"));
        }
    }
    o.push_str("    init : BOOL;\n");
    for (i, b) in bindings.iter().enumerate() {
        if b.direction == "both" {
            o.push_str(&format!("    last{} : {};\n", i + 1, b.ty));
        }
    }
    o.push_str("END_VAR\n");

    // ---- one-shot configuration ----
    o.push_str("    IF NOT init THEN\n");
    let ind = "        ";
    for engine in &engines {
        o.push_str(&format!("{ind}{engine}.Execute := TRUE;\n"));
        o.push_str(&format!(
            "{ind}{engine}.CycleTime := {};\n",
            fmt_real(broker.cycle)
        ));
        o.push_str(&format!("{ind}{engine}.Dev := {};\n", st_str(&broker.dev)));
        o.push_str(&format!(
            "{ind}{engine}.Host := {};\n",
            st_str(&broker.host)
        ));
        o.push_str(&format!("{ind}{engine}.Port := {};\n", broker.port));
        o.push_str(&format!(
            "{ind}{engine}.User := {};\n",
            st_str(&broker.user)
        ));
        o.push_str(&format!(
            "{ind}{engine}.Pass := {};\n",
            st_str(&broker.pass)
        ));
        o.push_str(&format!("{ind}{engine}.MqttVer := {};\n", broker.mqtt_ver));
        o.push_str(&format!(
            "{ind}{engine}.Transport := {};\n",
            broker.transport
        ));
        o.push_str(&format!("{ind}{engine}.Clean := TRUE;\n"));
        if broker.use_tls {
            o.push_str(&format!("{ind}{engine}.UseTls := TRUE;\n"));
        }
        if broker.insecure {
            o.push_str(&format!("{ind}{engine}.TlsInsecure := TRUE;\n"));
        }
        if !broker.ca.is_empty() {
            o.push_str(&format!(
                "{ind}{engine}.TlsCaFile := {};\n",
                st_str(&broker.ca)
            ));
        }
        if !broker.cert.is_empty() {
            o.push_str(&format!(
                "{ind}{engine}.TlsCertFile := {};\n",
                st_str(&broker.cert)
            ));
        }
        if !broker.key.is_empty() {
            o.push_str(&format!(
                "{ind}{engine}.TlsKeyFile := {};\n",
                st_str(&broker.key)
            ));
        }
        o.push_str(&format!("{ind}{engine}.HbS := 30;\n"));
    }
    for (i, b) in bindings.iter().enumerate() {
        let p = format!("{ind}{}", chan_of(i));
        o.push_str(&format!("{p}.En := TRUE;\n"));
        o.push_str(&format!("{p}.Kind := {};\n", b.kind));
        o.push_str(&format!("{p}.ObjId := {};\n", st_str(&b.obj_id)));
        o.push_str(&format!("{p}.Name := {};\n", st_str(&b.name)));
        if !b.unit.is_empty() {
            o.push_str(&format!("{p}.Unit := {};\n", st_str(&b.unit)));
        }
        if !b.device_class.is_empty() {
            o.push_str(&format!("{p}.DevCls := {};\n", st_str(&b.device_class)));
        }
        if !b.topic.is_empty() {
            o.push_str(&format!("{p}.Topic := {};\n", st_str(&b.topic)));
        }
        if !b.opts.is_empty() {
            o.push_str(&format!("{p}.Opts := {};\n", st_str(&b.opts)));
        }
        if b.kind == 11 && !b.temp_unit.is_empty() {
            o.push_str(&format!("{p}.TempUnit := {};\n", st_str(&b.temp_unit)));
        }
        if b.min != 0.0 || b.max != 0.0 {
            o.push_str(&format!("{p}.MinV := {};\n", fmt_real(b.min)));
            o.push_str(&format!("{p}.MaxV := {};\n", fmt_real(b.max)));
        }
        if b.step != 0.0 {
            o.push_str(&format!("{p}.StepV := {};\n", fmt_real(b.step)));
        }
        if b.kind == 11 {
            // the mode state must be one of the advertised modes
            // from the start or HA renders it unknown until the
            // first mode command arrives
            let modes = if b.opts.is_empty() {
                "off,heat,auto"
            } else {
                b.opts.as_str()
            };
            let first = modes.split(',').next().unwrap_or("off").trim();
            o.push_str(&format!("{p}.Txt := {};\n", st_str(first)));
        }
        if b.auto_wr {
            o.push_str(&format!("{p}.AutoWr := TRUE;\n"));
        }
    }
    o.push_str("        init := TRUE;\n");
    o.push_str("    END_IF;\n");

    // ---- per-scan value wiring ----
    for (i, b) in bindings.iter().enumerate() {
        let p = chan_of(i);
        let fld = in_field(b.kind);
        if b.direction == "plc_to_ha" || b.direction == "both" {
            if b.direction == "both" && !single {
                // keep HA AutoWr commands from being overwritten
                // every scan — only write on change
                o.push_str(&format!(
                    "    IF {} <> last{} THEN\n        {p}.{fld} := {};\n",
                    b.var,
                    i + 1,
                    b.var
                ));
                if b.kind == 9 {
                    // light: brightness implies on/off — without the
                    // coupling an HA ON would be undone by the stale
                    // BVal while the PLC only drives the dimmer
                    o.push_str(&format!("        {p}.BVal := {} > 0.5;\n", b.var));
                }
                o.push_str(&format!(
                    "        last{} := {};\n    END_IF;\n",
                    i + 1,
                    b.var
                ));
            } else {
                o.push_str(&format!("    {p}.{fld} := {};\n", b.var));
                if b.kind == 9 {
                    o.push_str(&format!("    {p}.BVal := {} > 0.5;\n", b.var));
                }
            }
        }
        // climate: the current temperature is a pure plc_to_ha input
        // independent of the primary direction — the thermostat card
        // renders it next to the target
        if b.kind == 11 && !b.var2.is_empty() {
            o.push_str(&format!("    {p}.Value := {};\n", b.var2));
        }
    }
    for engine in &engines {
        o.push_str(&format!("    {engine}();\n"));
    }
    let conn_expr = engines
        .iter()
        .map(|e| format!("{e}.Connected"))
        .collect::<Vec<_>>()
        .join(" AND ");
    o.push_str(&format!("    Connected := {conn_expr};\n"));
    for (i, b) in bindings.iter().enumerate() {
        let p = chan_of(i);
        if b.direction == "ha_to_plc" || b.direction == "both" {
            let name = if b.direction == "both" {
                format!("{}_State", b.var)
            } else {
                b.var.clone()
            };
            // FB_HaEntity exposes OutValue/OutBVal/OutTxt/OutValue2;
            // FB_HaBridge's channel struct carries the same state as
            // Value/BVal/Txt/Value2.
            let src = match b.kind {
                4 => format!("{p}.Event"),
                6 => format!("{p}.RxTxt"),
                _ => format!("{p}.{}", out_field(b.kind, &b.ty, single)),
            };
            o.push_str(&format!("    {} := {};\n", name, src));
        }
    }
    o.push_str("END_FUNCTION_BLOCK\n");
    o
}

/* ------------------------------------------------------------------ */
/* tiny HTTP client                                                    */
/* ------------------------------------------------------------------ */

fn find_subslice(hay: &[u8], needle: &[u8]) -> Option<usize> {
    if needle.is_empty() {
        return Some(0);
    }
    hay.windows(needle.len()).position(|w| w == needle)
}

fn parse_url(url: &str) -> Result<(String, String, u16, String), String> {
    let (scheme, rest) = url
        .split_once("://")
        .ok_or_else(|| "URL must start with http:// or https://".to_string())?;
    let scheme = scheme.to_ascii_lowercase();
    if scheme != "http" && scheme != "https" {
        return Err(format!("unsupported URL scheme `{scheme}`"));
    }
    let (authority, path) = match rest.find('/') {
        Some(i) => (&rest[..i], &rest[i..]),
        None => (rest, "/"),
    };
    if authority.is_empty() {
        return Err("URL has no host".into());
    }
    let default_port = if scheme == "https" { 443 } else { 80 };
    let (host, port) = if authority.starts_with('[') {
        let end = authority
            .find(']')
            .ok_or_else(|| "malformed IPv6 URL".to_string())?;
        let host = authority[1..end].to_string();
        let port = authority[end + 1..]
            .strip_prefix(':')
            .and_then(|p| p.parse().ok())
            .unwrap_or(default_port);
        (host, port)
    } else if let Some((h, p)) = authority.rsplit_once(':') {
        (h.to_string(), p.parse().unwrap_or(default_port))
    } else {
        (authority.to_string(), default_port)
    };
    Ok((scheme, host, port, path.to_string()))
}

fn http_get(url: &str, token: &str) -> Result<(u16, Vec<u8>), String> {
    let (scheme, host, port, path) = parse_url(url)?;
    if scheme == "https" {
        return curl_get(url, token);
    }
    let addr = (host.as_str(), port)
        .to_socket_addrs()
        .map_err(|e| format!("resolve {host}:{port}: {e}"))?
        .next()
        .ok_or_else(|| format!("resolve {host}:{port}: no address"))?;
    let mut s = TcpStream::connect_timeout(&addr, Duration::from_secs(8))
        .map_err(|e| format!("connect {host}:{port}: {e}"))?;
    s.set_read_timeout(Some(Duration::from_secs(10))).ok();
    s.set_write_timeout(Some(Duration::from_secs(10))).ok();
    let req = format!(
        "GET {path} HTTP/1.1\r\nHost: {host}:{port}\r\nAuthorization: Bearer {token}\r\n\
         Accept: application/json\r\nUser-Agent: tplc-ha/0.1\r\nConnection: close\r\n\r\n"
    );
    s.write_all(req.as_bytes())
        .map_err(|e| format!("send request: {e}"))?;
    let mut raw = Vec::new();
    s.read_to_end(&mut raw)
        .map_err(|e| format!("read response: {e}"))?;
    parse_http_response(&raw)
}

fn parse_http_response(raw: &[u8]) -> Result<(u16, Vec<u8>), String> {
    let hdr_end = find_subslice(raw, b"\r\n\r\n")
        .ok_or_else(|| "malformed HTTP response (no header terminator)".to_string())?;
    let head = String::from_utf8_lossy(&raw[..hdr_end]);
    let body = &raw[hdr_end + 4..];
    let mut lines = head.split("\r\n");
    let status_line = lines.next().unwrap_or("");
    let code: u16 = status_line
        .split_whitespace()
        .nth(1)
        .and_then(|s| s.parse().ok())
        .ok_or_else(|| format!("malformed HTTP status line: {status_line}"))?;
    let mut chunked = false;
    let mut content_len: Option<usize> = None;
    for line in lines {
        let Some((k, v)) = line.split_once(':') else {
            continue;
        };
        let k = k.trim().to_ascii_lowercase();
        let v = v.trim();
        if k == "transfer-encoding" && v.to_ascii_lowercase().contains("chunked") {
            chunked = true;
        } else if k == "content-length" {
            content_len = v.parse().ok();
        }
    }
    let body = if chunked {
        decode_chunked(body)?
    } else if let Some(n) = content_len {
        body[..n.min(body.len())].to_vec()
    } else {
        body.to_vec()
    };
    Ok((code, body))
}

fn decode_chunked(mut b: &[u8]) -> Result<Vec<u8>, String> {
    let mut out = Vec::new();
    loop {
        let line_end =
            find_subslice(b, b"\r\n").ok_or_else(|| "truncated chunked body".to_string())?;
        let line = String::from_utf8_lossy(&b[..line_end]);
        let size = usize::from_str_radix(line.split(';').next().unwrap_or("").trim(), 16)
            .map_err(|_| format!("bad chunk size `{line}`"))?;
        b = &b[line_end + 2..];
        if size == 0 {
            break;
        }
        if b.len() < size + 2 {
            return Err("truncated chunk data".into());
        }
        out.extend_from_slice(&b[..size]);
        b = &b[size + 2..];
    }
    Ok(out)
}

/// HTTPS via curl, with the token in a 0600 config file (never argv).
fn curl_get(url: &str, token: &str) -> Result<(u16, Vec<u8>), String> {
    let stamp = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or(0);
    let cfg = std::env::temp_dir().join(format!("tplc-ha-{}-{stamp}.cfg", std::process::id()));
    let safe_token = token.replace('"', "").replace(['\n', '\r'], "");
    let text = format!(
        "header = \"Authorization: Bearer {safe_token}\"\nheader = \"Accept: application/json\"\n"
    );
    {
        let mut f = std::fs::File::create(&cfg)
            .map_err(|e| format!("https needs curl (temp file): {e}"))?;
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let _ = f.set_permissions(std::fs::Permissions::from_mode(0o600));
        }
        f.write_all(text.as_bytes())
            .map_err(|e| format!("https needs curl (write config): {e}"))?;
    }
    let out = std::process::Command::new("curl")
        .args([
            "--silent",
            "--show-error",
            "--max-time",
            "10",
            "--max-redirs",
            "2",
            "--config",
        ])
        .arg(&cfg)
        .args(["--write-out", "\\n__TPLCHTTP__%{http_code}"])
        .arg(url)
        .output();
    let _ = std::fs::remove_file(&cfg);
    let out = out
        .map_err(|e| format!("https URL needs `curl` on PATH (or use http:// on the LAN): {e}"))?;
    if !out.status.success() {
        let err = String::from_utf8_lossy(&out.stderr);
        return Err(format!("curl failed: {}", err.trim()));
    }
    let text = String::from_utf8_lossy(&out.stdout);
    let marker = "__TPLCHTTP__";
    let Some(pos) = text.rfind(marker) else {
        return Err("curl response missing status marker".into());
    };
    let code: u16 = text[pos + marker.len()..]
        .trim()
        .parse()
        .map_err(|_| "curl returned a bad HTTP status".to_string())?;
    Ok((code, text[..pos].as_bytes().to_vec()))
}

/* ------------------------------------------------------------------ */
/* naming helpers                                                      */
/* ------------------------------------------------------------------ */

fn truncate(s: &str, n: usize) -> String {
    s.chars().take(n).collect()
}

/// Last path segment — `Main.PV` → `PV` (a generated FB pin must be a
/// plain identifier).
pub(crate) fn pin_name(s: &str) -> String {
    s.trim()
        .rsplit('.')
        .next()
        .unwrap_or(s.trim())
        .trim()
        .to_string()
}

/// `outdoor_temperature` → `OutdoorTemperature`
pub fn ident_from(s: &str) -> String {
    let mut out = String::new();
    let mut up = true;
    for c in s.chars() {
        if c.is_ascii_alphanumeric() {
            if up {
                out.push(c.to_ascii_uppercase());
                up = false;
            } else {
                out.push(c);
            }
        } else {
            up = true;
        }
    }
    if out.is_empty()
        || out
            .chars()
            .next()
            .map(|c| c.is_ascii_digit())
            .unwrap_or(false)
    {
        out.insert(0, 'V');
    }
    truncate(&out, 31)
}

/// `OutdoorTemperature` → `outdoor_temperature`
fn obj_id_from_var(s: &str) -> String {
    let mut out = String::new();
    for (i, c) in s.chars().enumerate() {
        if c.is_ascii_uppercase() {
            if i > 0 {
                out.push('_');
            }
            out.push(c.to_ascii_lowercase());
        } else if c.is_ascii_alphanumeric() {
            out.push(c.to_ascii_lowercase());
        } else {
            out.push('_');
        }
    }
    let out = out.trim_matches('_').to_string();
    if out.is_empty() {
        "signal".into()
    } else {
        out
    }
}

/// `outdoor_temperature` → `Outdoor temperature`
pub fn humanize(s: &str) -> String {
    let mut out = String::new();
    let mut up = true;
    for c in s.chars() {
        if c == '_' || c == '-' || c == '.' {
            out.push(' ');
            up = true;
        } else if up {
            out.push(c.to_ascii_uppercase());
            up = false;
        } else {
            out.push(c);
        }
    }
    out.trim().to_string()
}

/* ------------------------------------------------------------------ */
/* tests                                                               */
/* ------------------------------------------------------------------ */

#[cfg(test)]
mod tests {
    use super::*;

    fn mqtt_broker() -> HaBroker {
        HaBroker {
            link: "mqtt".into(),
            ..HaBroker::default()
        }
    }

    #[test]
    fn parses_entities_and_maps_kinds() {
        let raw = r#"[
          {"entity_id":"sensor.outdoor_temperature","state":"21.5",
           "attributes":{"friendly_name":"Outdoor temperature","unit_of_measurement":"°C",
                         "device_class":"temperature","min":-20,"max":50,"step":0.5}},
          {"entity_id":"switch.pump","state":"on","attributes":{"friendly_name":"Pump"}},
          {"entity_id":"light.kitchen","state":"off","attributes":{}},
          {"entity_id":"camera.drive","state":"idle","attributes":{}},
          {"entity_id":"select.mode","state":"auto",
           "attributes":{"options":["off","auto","manual"]}},
          {"entity_id":"cover.shutter","state":"open","attributes":{"current_position":42}},
          {"entity_id":"climate.thermostat","state":"heat",
           "attributes":{"hvac_modes":["off","heat","auto"],"temperature":21.5,
                         "current_temperature":19.5,"min_temp":5,"max_temp":35}}
        ]"#;
        let vals: Vec<Value> = serde_json::from_str(raw).unwrap();
        let ents: Vec<HaEntity> = vals.iter().filter_map(entity_from_value).collect();
        assert_eq!(ents.len(), 7);
        assert_eq!(ents[0].kind, 0);
        assert_eq!(ents[0].suggested_var, "OutdoorTemperature");
        assert_eq!(
            ents[0].import_topic,
            "homeassistant/sensor/outdoor_temperature/state"
        );
        assert_eq!(ents[1].kind, 2);
        assert_eq!(ents[1].direction, "both");
        assert!(ents[1].writable);
        assert_eq!(ents[2].kind, 9);
        assert!(!ents[3].supported);
        assert_eq!(ents[4].kind, 8);
        assert_eq!(ents[4].direction, "both");
        assert!(ents[4].writable);
        assert_eq!(ents[4].options.as_deref(), Some("off,auto,manual"));
        assert_eq!(ents[5].kind, 10);
        assert_eq!(ents[6].kind, 11);
        assert_eq!(ents[6].options.as_deref(), Some("off,heat,auto"));
        assert_eq!(ents[6].min, Some(5.0));
        assert_eq!(ents[6].max, Some(35.0));
    }

    #[test]
    fn import_and_export_bindings() {
        let e = HaEntity {
            entity_id: "sensor.outdoor_temperature".into(),
            domain: "sensor".into(),
            object_id: "outdoor_temperature".into(),
            name: "Outdoor temperature".into(),
            state: "21.5".into(),
            unit: Some("°C".into()),
            device_class: Some("temperature".into()),
            min: Some(-20.0),
            max: Some(50.0),
            step: Some(0.5),
            state_class: None,
            icon: None,
            precision: None,
            options: None,
            kind: 0,
            direction: "plc_to_ha".into(),
            supported: true,
            writable: false,
            import_topic: "homeassistant/sensor/outdoor_temperature/state".into(),
            suggested_var: "OutdoorTemperature".into(),
        };
        let imp = import_binding(&e, None);
        assert_eq!(imp.kind, 7);
        assert_eq!(imp.ty, "LREAL");
        assert_eq!(imp.topic, e.import_topic);
        let exp = export_binding(&e, Some("Main.PV")).unwrap();
        assert_eq!(exp.kind, 0);
        assert_eq!(exp.var, "PV");
        assert_eq!(exp.obj_id, "outdoor_temperature");
    }

    #[test]
    fn signal_binding_infers_kind() {
        let b = signal_binding(
            "Main.Pump",
            Some("BOOL"),
            None,
            None,
            None,
            None,
            None,
            None,
            None,
            None,
            None,
            None,
            None,
            None,
        )
        .unwrap();
        assert_eq!(b.kind, 1);
        assert_eq!(b.obj_id, "pump");
        assert_eq!(b.name, "Pump");
        assert_eq!(b.var, "Pump");
        assert_eq!(b.direction, "plc_to_ha");
        let n = signal_binding(
            "SP",
            Some("LREAL"),
            Some(3),
            Some("Setpoint"),
            None,
            Some("degC"),
            None,
            Some(0.0),
            Some(100.0),
            Some(0.5),
            None,
            None,
            None,
            None,
        )
        .unwrap();
        assert_eq!(n.kind, 3);
        assert!(n.auto_wr);
        assert_eq!(n.unit, "degC");
    }

    #[test]
    fn renders_single_and_group() {
        let b = signal_binding(
            "Main.PV",
            Some("LREAL"),
            Some(0),
            Some("PV"),
            Some("pv"),
            Some("degC"),
            Some("temperature"),
            None,
            None,
            None,
            None,
            None,
            None,
            None,
        )
        .unwrap();
        let one = render_st("FB_HaGen", &[b.clone()], &mqtt_broker());
        assert!(one.contains("FUNCTION_BLOCK FB_HaGen"));
        assert!(one.contains("ha.Kind := 0;"));
        assert!(one.contains("ha.Value := PV;"));
        assert!(one.contains("Connected := ha.Connected;"));
        let b2 = signal_binding(
            "Main.Pump",
            Some("BOOL"),
            Some(2),
            Some("Pump"),
            Some("pump"),
            None,
            None,
            None,
            None,
            None,
            None,
            None,
            None,
            None,
        )
        .unwrap();
        let two = render_st("FB_HaGen", &[b, b2], &mqtt_broker());
        assert!(two.contains("br1.CHAN[1].Kind := 0;"));
        assert!(two.contains("br1.CHAN[2].Kind := 2;"));
        assert!(two.contains("Pump_State := br1.CHAN[2].BVal;"));
        assert!(two.contains("Connected := br1.Connected;"));
    }

    #[test]
    fn fans_out_beyond_sixteen_channels() {
        let bs: Vec<HaBinding> = (0..17)
            .map(|i| {
                signal_binding(
                    &format!("V{i}"),
                    Some("LREAL"),
                    Some(0),
                    None,
                    None,
                    None,
                    None,
                    None,
                    None,
                    None,
                    None,
                    None,
                    None,
                    None,
                )
                .unwrap()
            })
            .collect();
        let st = render_st("FB_HaGen", &bs, &mqtt_broker());
        assert!(st.contains("br1.CHAN[16].Kind := 0;"));
        assert!(st.contains("br2.CHAN[1].Kind := 0;"));
        assert!(st.contains("Connected := br1.Connected AND br2.Connected;"));
    }

    #[test]
    fn renders_bool_import_from_bval() {
        let e = HaEntity {
            entity_id: "binary_sensor.door".into(),
            domain: "binary_sensor".into(),
            object_id: "door".into(),
            name: "Door".into(),
            state: "on".into(),
            unit: None,
            device_class: None,
            min: None,
            max: None,
            step: None,
            state_class: None,
            icon: None,
            precision: None,
            options: None,
            kind: 1,
            direction: "plc_to_ha".into(),
            supported: true,
            writable: false,
            import_topic: "homeassistant/binary_sensor/door/state".into(),
            suggested_var: "Door".into(),
        };
        let b = import_binding(&e, None);
        let one = render_st("FB_HaGen", &[b.clone()], &mqtt_broker());
        assert!(one.contains("ha.Kind := 7;"));
        assert!(one.contains("Door := ha.OutBVal;"));
        let two = render_st("FB_HaGen", &[b.clone(), b], &mqtt_broker());
        assert!(two.contains("Door := br1.CHAN[1].BVal;"));
    }

    #[test]
    fn parses_mqtt_broker_urls() {
        let p = parse_mqtt_url("homeassistant.local:1883").unwrap();
        assert_eq!(p.host, "homeassistant.local");
        assert_eq!(p.port, 1883);
        assert_eq!(p.transport, 1);
        assert!(!p.use_tls);
        assert!(!p.has_auth);

        let p = parse_mqtt_url("mqtts://user%40ha:p%40ss@broker.example").unwrap();
        assert_eq!(p.host, "broker.example");
        assert_eq!(p.port, 8883);
        assert_eq!(p.user, "user@ha");
        assert_eq!(p.pass, "p@ss");
        assert!(p.has_auth);
        assert_eq!(p.transport, 2);
        assert!(p.use_tls);

        let p = parse_mqtt_url("https://ha.example:4443/mqtt?ingress=1").unwrap();
        assert_eq!(p.host, "ha.example/mqtt?ingress=1");
        assert_eq!(p.port, 4443);
        assert_eq!(p.transport, 4);
        assert!(p.use_tls);

        let p = parse_mqtt_url("http://ha.example/mqtt").unwrap();
        assert_eq!(p.host, "ha.example/mqtt");
        assert_eq!(p.port, 80);
        assert_eq!(p.transport, 3);
        assert!(!p.use_tls);

        assert!(parse_mqtt_url("ftp://ha.example").is_err());
        assert!(parse_mqtt_url("mqtt://ha.example:0").is_err());
    }

    #[test]
    fn mqtt_url_renders_as_decomposed_block_config() {
        let mut broker = mqtt_broker();
        apply_mqtt_url(&mut broker, "https://ha.example:4443/mqtt").unwrap();
        let b = signal_binding(
            "Main.PV",
            Some("LREAL"),
            Some(0),
            Some("PV"),
            Some("pv"),
            None,
            None,
            None,
            None,
            None,
            None,
            None,
            None,
            None,
        )
        .unwrap();
        let st = render_st("FB_HaGen", &[b], &broker);
        assert!(st.contains("ha.Host := 'ha.example/mqtt';"));
        assert!(st.contains("ha.Port := 4443;"));
        assert!(st.contains("ha.Transport := 4;"));
        assert!(st.contains("ha.UseTls := TRUE;"));

        let mut broker = mqtt_broker();
        broker.user = "kept".into();
        broker.pass = "secret".into();
        apply_mqtt_url(&mut broker, "mqtt://broker.example:1884").unwrap();
        assert_eq!(broker.user, "kept");
        assert_eq!(broker.pass, "secret");
        apply_mqtt_url(&mut broker, "mqtt://u%40x:p%2Fq@broker.example:1884").unwrap();
        assert_eq!(broker.user, "u@x");
        assert_eq!(broker.pass, "p/q");
    }

    #[test]
    fn auto_link_renders_autowr_for_bidir_kinds() {
        // link=auto -> FB_HaSync; a switch binding must carry AutoWr or
        // HA commands are received but never latch — the entity exists
        // yet cannot be toggled.
        let broker = HaBroker {
            link: "auto".into(),
            ..HaBroker::default()
        };
        let sw = signal_binding(
            "Pump",
            Some("BOOL"),
            Some(2),
            Some("Pump"),
            None,
            None,
            None,
            None,
            None,
            None,
            None,
            None,
            None,
            None,
        )
        .unwrap();
        let st = render_st("FB_HaGen", &[sw], &broker);
        assert!(st.contains("sync1.AutoWr := TRUE;"), "{st}");

        let sns = signal_binding(
            "PV",
            Some("LREAL"),
            Some(0),
            Some("PV"),
            None,
            None,
            None,
            None,
            None,
            None,
            None,
            None,
            None,
            None,
        )
        .unwrap();
        let st = render_st("FB_HaGen", &[sns], &broker);
        assert!(!st.contains("AutoWr"), "{st}");
    }

    #[test]
    fn http_client_parses_chunked() {
        let body = b"5\r\nhello\r\n0\r\n\r\n";
        assert_eq!(decode_chunked(body).unwrap(), b"hello");
        let raw = b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n";
        let (code, body) = parse_http_response(raw).unwrap();
        assert_eq!(code, 200);
        assert_eq!(body, b"hello");
        let raw = b"HTTP/1.1 401 Unauthorized\r\nContent-Length: 2\r\n\r\nno";
        let (code, body) = parse_http_response(raw).unwrap();
        assert_eq!(code, 401);
        assert_eq!(body, b"no");
    }

    #[test]
    fn parses_urls() {
        assert_eq!(
            parse_url("http://homeassistant.local:8123/api/states").unwrap(),
            (
                "http".into(),
                "homeassistant.local".into(),
                8123,
                "/api/states".into()
            )
        );
        assert_eq!(
            parse_url("https://ha.example.com").unwrap(),
            ("https".into(), "ha.example.com".into(), 443, "/".into())
        );
        assert!(parse_url("ftp://x").is_err());
    }
}
