//! `tplc ha …` — Home Assistant discovery and high-level binding
//! generation.  Thin CLI over `crate::ha`, which is also the
//! `ha_discover` meta-op backend for the WebUI.

use crate::ha::{
    apply_mqtt_url, export_binding, fetch_entities, humanize, import_binding, render_st,
    signal_binding, HaBinding, HaBroker, HaConn, HaEntity,
};

const USAGE: &str = "\
tplc ha — Home Assistant discovery + signal onboarding

USAGE:
  tplc ha discover --url URL --token TOKEN [--json] [--domain LIST] [--filter TEXT] [--limit N]
  tplc ha add --entity ID[=VAR] … [options]        import existing HA entities
  tplc ha add --signal VAR[:TYPE[:KIND[:OBJ]]] … [options]   export PLC signals
  tplc ha add … --out FILE                          write generated ST (default stdout)
  tplc ha add … --json                              emit the binding plan as JSON

COMMON OPTIONS (add):
  --mode auto|import|export   entity handling (default auto = import)
  --device ID                 MQTT topic root / HA device id (default tplc)
  --mqtt-url URL               broker URL: mqtt:// mqtts:// ws:// wss://
                               (http(s):// select MQTT-over-WebSocket)
  --host H --port P --user U --pass P
  --tls --insecure --ca F --cert F --key F
  --link auto|mqtt|api        transport (default mqtt; auto = MQTT first)
  --ha-url URL --ha-token T   Home Assistant REST endpoint (api/auto)
  --cycle S                   scan time seconds (default 0.1)
  --name-fb NAME              generated FUNCTION_BLOCK name
  --var NAME                  PLC variable (single --entity only)
  --name N --obj ID --unit U --dev-class C --min V --max V --step V
  --state-class S --icon I --entity-category C --precision N
                              readout/display metadata (single binding only)
  --opts a,b,c                kind 8 select options (every select binding)
  --modes a,b,c               kind 11 hvac modes (every climate binding,
                              default off,heat,auto)
  --var2 VAR                  kind 11 climate: secondary PLC input for the
                              current temperature (LREAL)
  --temp-unit C|F             kind 11 climate: HA temperature_unit for the
                              MQTT discovery payload (default: HA system unit)

ENV:
  TPLC_HA_TOKEN / HA_TOKEN    used when --token is omitted
  TPLC_MQTT_PASS              used when --pass is omitted
";

pub fn cmd_ha(args: &[String]) -> i32 {
    let sub = args.first().map(|s| s.as_str()).unwrap_or("");
    match sub {
        "discover" => discover(&args[1..]),
        "add" => add(&args[1..]),
        "help" | "--help" | "-h" | "" => {
            eprint!("{USAGE}");
            if sub.is_empty() {
                2
            } else {
                0
            }
        }
        other => {
            eprintln!("tplc ha: unknown subcommand `{other}` (discover|add)");
            2
        }
    }
}

struct Opts {
    url: String,
    token: String,
    json: bool,
    domain: Vec<String>,
    filter: String,
    limit: usize,
}

fn discover(args: &[String]) -> i32 {
    let mut o = Opts {
        url: String::new(),
        token: String::new(),
        json: false,
        domain: Vec::new(),
        filter: String::new(),
        limit: 0,
    };
    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--url" => {
                i += 1;
                o.url = args.get(i).cloned().unwrap_or_default();
            }
            "--token" => {
                i += 1;
                o.token = args.get(i).cloned().unwrap_or_default();
            }
            "--json" => o.json = true,
            "--domain" => {
                i += 1;
                o.domain = args
                    .get(i)
                    .map(|s| s.split(',').map(|x| x.trim().to_string()).collect())
                    .unwrap_or_default();
            }
            "--filter" => {
                i += 1;
                o.filter = args.get(i).cloned().unwrap_or_default().to_lowercase();
            }
            "--limit" => {
                i += 1;
                o.limit = args.get(i).and_then(|s| s.parse().ok()).unwrap_or(0);
            }
            s => {
                eprintln!("tplc ha discover: unknown option `{s}`");
                return 2;
            }
        }
        i += 1;
    }
    if o.url.is_empty() {
        eprintln!("tplc ha discover: --url is required (e.g. http://homeassistant.local:8123)");
        return 2;
    }
    if o.token.is_empty() {
        o.token = std::env::var("TPLC_HA_TOKEN")
            .or_else(|_| std::env::var("HA_TOKEN"))
            .unwrap_or_default();
    }
    let conn = HaConn {
        url: o.url,
        token: o.token,
    };
    let entities = match fetch_entities(&conn) {
        Ok(e) => e,
        Err(e) => {
            eprintln!("tplc ha discover: {e}");
            return 1;
        }
    };
    let shown: Vec<&HaEntity> = entities
        .iter()
        .filter(|e| o.domain.is_empty() || o.domain.iter().any(|d| d == &e.domain))
        .filter(|e| {
            o.filter.is_empty()
                || e.entity_id.to_lowercase().contains(&o.filter)
                || e.name.to_lowercase().contains(&o.filter)
        })
        .take(if o.limit == 0 { usize::MAX } else { o.limit })
        .collect();
    if o.json {
        println!(
            "{}",
            serde_json::to_string_pretty(&serde_json::json!({ "entities": shown }))
                .unwrap_or_default()
        );
        return 0;
    }
    println!(
        "{:<42} {:<12} {:<10} {:<10} {}",
        "entity", "state", "unit", "export", "name"
    );
    for e in shown {
        println!(
            "{:<42} {:<12} {:<10} {:<10} {}",
            e.entity_id,
            trunc(&e.state, 12),
            e.unit.as_deref().unwrap_or(""),
            if e.supported { "yes" } else { "read-only" },
            e.name
        );
    }
    0
}

struct AddOpts {
    entities: Vec<(String, Option<String>)>,
    signals: Vec<String>,
    url: String,
    token: String,
    mode: String,
    broker: HaBroker,
    out: Option<String>,
    json: bool,
    fb_name: String,
    var: Option<String>,
    name: Option<String>,
    obj: Option<String>,
    unit: Option<String>,
    dev_class: Option<String>,
    min: Option<f64>,
    max: Option<f64>,
    step: Option<f64>,
    state_class: Option<String>,
    icon: Option<String>,
    entity_category: Option<String>,
    precision: Option<i32>,
    opts: Option<String>,
    modes: Option<String>,
    var2: Option<String>,
    temp_unit: Option<String>,
}

fn add(args: &[String]) -> i32 {
    let mut o = AddOpts {
        entities: Vec::new(),
        signals: Vec::new(),
        url: String::new(),
        token: String::new(),
        mode: "auto".into(),
        broker: HaBroker {
            link: "mqtt".into(),
            ..HaBroker::default()
        },
        out: None,
        json: false,
        fb_name: "FB_HaGenerated".into(),
        var: None,
        name: None,
        obj: None,
        unit: None,
        dev_class: None,
        min: None,
        max: None,
        step: None,
        state_class: None,
        icon: None,
        entity_category: None,
        precision: None,
        opts: None,
        modes: None,
        var2: None,
        temp_unit: None,
    };
    let mut i = 0;
    while i < args.len() {
        let a = args[i].as_str();
        let val = |i: &mut usize| -> String {
            *i += 1;
            args.get(*i).cloned().unwrap_or_default()
        };
        match a {
            "--entity" => {
                let spec = val(&mut i);
                let (id, var) = match spec.split_once('=') {
                    Some((id, v)) if !v.is_empty() => (id.to_string(), Some(v.to_string())),
                    _ => (spec, None),
                };
                o.entities.push((id, var));
            }
            "--signal" => o.signals.push(val(&mut i)),
            "--url" => o.url = val(&mut i),
            "--token" => o.token = val(&mut i),
            "--mode" => o.mode = val(&mut i),
            "--device" => o.broker.dev = val(&mut i),
            "--mqtt-url" => {
                let url = val(&mut i);
                if let Err(e) = apply_mqtt_url(&mut o.broker, &url) {
                    eprintln!("tplc ha add: invalid --mqtt-url `{url}`: {e}");
                    return 2;
                }
            }
            "--host" => o.broker.host = val(&mut i),
            "--port" => o.broker.port = val(&mut i).parse().unwrap_or(1883),
            "--user" => o.broker.user = val(&mut i),
            "--pass" => o.broker.pass = val(&mut i),
            "--tls" => o.broker.use_tls = true,
            "--insecure" => o.broker.insecure = true,
            "--ca" => o.broker.ca = val(&mut i),
            "--cert" => o.broker.cert = val(&mut i),
            "--key" => o.broker.key = val(&mut i),
            "--cycle" => o.broker.cycle = val(&mut i).parse().unwrap_or(0.1),
            "--link" => o.broker.link = val(&mut i),
            "--ha-url" => o.broker.ha_url = val(&mut i),
            "--ha-token" => o.broker.ha_token = val(&mut i),
            "--state-class" => o.state_class = Some(val(&mut i)),
            "--icon" => o.icon = Some(val(&mut i)),
            "--entity-category" => o.entity_category = Some(val(&mut i)),
            "--precision" => o.precision = val(&mut i).parse().ok(),
            "--opts" => o.opts = Some(val(&mut i)),
            "--modes" => o.modes = Some(val(&mut i)),
            "--var2" => o.var2 = Some(val(&mut i)),
            "--temp-unit" => o.temp_unit = Some(val(&mut i)),
            "--out" => o.out = Some(val(&mut i)),
            "--json" => o.json = true,
            "--name-fb" => o.fb_name = val(&mut i),
            "--var" => o.var = Some(val(&mut i)),
            "--name" => o.name = Some(val(&mut i)),
            "--obj" => o.obj = Some(val(&mut i)),
            "--unit" => o.unit = Some(val(&mut i)),
            "--dev-class" => o.dev_class = Some(val(&mut i)),
            "--min" => o.min = val(&mut i).parse().ok(),
            "--max" => o.max = val(&mut i).parse().ok(),
            "--step" => o.step = val(&mut i).parse().ok(),
            "--help" | "-h" => {
                eprint!("{USAGE}");
                return 0;
            }
            s => {
                eprintln!("tplc ha add: unknown option `{s}`");
                return 2;
            }
        }
        i += 1;
    }
    if o.entities.is_empty() && o.signals.is_empty() {
        eprintln!("tplc ha add: give at least one --entity or --signal");
        return 2;
    }
    if o.token.is_empty() {
        o.token = std::env::var("TPLC_HA_TOKEN")
            .or_else(|_| std::env::var("HA_TOKEN"))
            .unwrap_or_default();
    }
    if o.broker.pass.is_empty() {
        o.broker.pass = std::env::var("TPLC_MQTT_PASS").unwrap_or_default();
    }
    if o.entities.len() + o.signals.len() > 1
        && (o.var.is_some()
            || o.name.is_some()
            || o.obj.is_some()
            || o.unit.is_some()
            || o.dev_class.is_some())
    {
        eprintln!("tplc ha add: --var/--name/--obj/--unit/--dev-class apply to a single binding");
        return 2;
    }

    let mut bindings: Vec<HaBinding> = Vec::new();

    // entities: fetch once when credentials are present, else build
    // offline from the entity id (domain/object id are enough).
    let fetched =
        if o.entities.is_empty() || o.url.is_empty() || o.token.is_empty() || o.mode == "export" {
            None
        } else {
            let conn = HaConn {
                url: o.url.clone(),
                token: o.token.clone(),
            };
            match fetch_entities(&conn) {
                Ok(e) => Some(e),
                Err(e) => {
                    eprintln!("tplc ha add: {e}");
                    return 1;
                }
            }
        };
    for (id, var) in &o.entities {
        let entity = fetched
            .as_ref()
            .and_then(|v| v.iter().find(|e| &e.entity_id == id))
            .cloned()
            .or_else(|| offline_entity(id));
        let Some(entity) = entity else {
            eprintln!("tplc ha add: `{id}` is not a valid entity id (expected domain.object_id)");
            return 2;
        };
        let var = var
            .clone()
            .or_else(|| o.var.clone())
            .or_else(|| Some(entity.suggested_var.clone()));
        let mode = if o.mode == "auto" {
            "import"
        } else {
            o.mode.as_str()
        };
        let b = match mode {
            "import" => import_binding(&entity, var.as_deref()),
            "export" => match export_binding(&entity, var.as_deref()) {
                Ok(b) => b,
                Err(e) => {
                    eprintln!("tplc ha add: {e}");
                    return 2;
                }
            },
            other => {
                eprintln!("tplc ha add: unknown --mode `{other}` (auto|import|export)");
                return 2;
            }
        };
        bindings.push(b);
    }

    for spec in &o.signals {
        let parts: Vec<&str> = spec.split(':').collect();
        let var = parts.first().copied().unwrap_or("");
        let ty = parts.get(1).copied().filter(|s| !s.is_empty());
        let kind = parts.get(2).and_then(|s| s.parse::<u32>().ok());
        let obj = parts.get(3).copied().filter(|s| !s.is_empty());
        let b = match signal_binding(
            var,
            ty,
            kind,
            o.name.as_deref(),
            obj.or(o.obj.as_deref()),
            o.unit.as_deref(),
            o.dev_class.as_deref(),
            o.min,
            o.max,
            o.step,
            o.state_class.as_deref(),
            o.icon.as_deref(),
            o.entity_category.as_deref(),
            o.precision,
        ) {
            Ok(b) => b,
            Err(e) => {
                eprintln!("tplc ha add: {e}");
                return 2;
            }
        };
        bindings.push(b);
    }

    // single-binding overrides for entity-derived values
    if bindings.len() == 1 {
        let b = &mut bindings[0];
        if let Some(n) = &o.name {
            b.name = n.clone();
        }
        if let Some(v) = &o.obj {
            b.obj_id = v.clone();
        }
        if let Some(u) = &o.unit {
            b.unit = u.clone();
        }
        if let Some(c) = &o.dev_class {
            b.device_class = c.clone();
        }
        if let Some(v) = o.min {
            b.min = v;
        }
        if let Some(v) = o.max {
            b.max = v;
        }
        if let Some(v) = o.step {
            b.step = v;
        }
        if let Some(v) = &o.state_class {
            b.state_class = v.clone();
        }
        if let Some(v) = &o.icon {
            b.icon = v.clone();
        }
        if let Some(v) = &o.entity_category {
            b.entity_category = v.clone();
        }
        if let Some(v) = o.precision {
            b.precision = v;
        }
    }

    // --opts/--modes/--var2 apply to every binding they fit —
    // single-binding or not, a select without options is useless
    for b in &mut bindings {
        if let Some(v) = &o.opts {
            if b.kind == 8 {
                b.opts = v.clone();
            }
        }
        if let Some(v) = &o.modes {
            if b.kind == 11 {
                b.opts = v.clone();
            }
        }
        if let Some(v) = &o.var2 {
            if b.kind == 11 {
                b.var2 = crate::ha::pin_name(v);
                b.ty2 = "LREAL".into();
            }
        }
        if let Some(v) = &o.temp_unit {
            if b.kind == 11 {
                let u = v.trim().to_ascii_uppercase();
                if u == "C" || u == "F" {
                    b.temp_unit = u;
                } else {
                    eprintln!("tplc ha add: --temp-unit must be C or F, got `{v}`");
                    return 2;
                }
            }
        }
    }

    // Reject configs HA would silently drop: a select with no options
    // and climate modes that are not real HVACMode values.
    const HVAC_MODES: [&str; 8] = [
        "off",
        "heat",
        "cool",
        "heat_cool",
        "auto",
        "fan_only",
        "dry",
        "emergency_heat",
    ];
    for b in bindings.iter_mut() {
        if b.kind == 8 && b.opts.trim().is_empty() {
            eprintln!(
                "tplc ha add: kind 8 (select) binding `{}` needs --opts a,b,c",
                b.obj_id
            );
            return 2;
        }
        if b.kind == 8 {
            for opt in b.opts.split(',') {
                if opt.trim().is_empty() {
                    eprintln!(
                        "tplc ha add: --opts for `{}` has an empty option",
                        b.obj_id
                    );
                    return 2;
                }
            }
        }
        if b.kind == 11 && !b.opts.trim().is_empty() {
            let mut modes = Vec::new();
            for m in b.opts.split(',') {
                let m = m.trim().to_ascii_lowercase();
                if !HVAC_MODES.contains(&m.as_str()) {
                    eprintln!(
                        "tplc ha add: `{}` mode `{m}` is not a valid HVAC mode \
                         (off, heat, cool, heat_cool, auto, fan_only, dry, \
                         emergency_heat) — HA would reject the whole config",
                        b.obj_id
                    );
                    return 2;
                }
                modes.push(m);
            }
            b.opts = modes.join(",");
        }
        if b.kind == 3 && !(b.max > b.min) {
            eprintln!(
                "tplc ha add: warning: number `{}` has no min/max — \
                 HA will not clamp its range",
                b.obj_id
            );
        }
    }

    let st = render_st(&o.fb_name, &bindings, &o.broker);
    if o.json {
        println!(
            "{}",
            serde_json::to_string_pretty(&serde_json::json!({
                "bindings": bindings,
                "broker": o.broker,
                "st": st,
            }))
            .unwrap_or_default()
        );
        return 0;
    }
    match o.out {
        Some(path) => match std::fs::write(&path, st) {
            Ok(()) => {
                println!("tplc ha: wrote {path}");
                0
            }
            Err(e) => {
                eprintln!("tplc ha: write {path}: {e}");
                1
            }
        },
        None => {
            print!("{st}");
            0
        }
    }
}

fn offline_entity(id: &str) -> Option<HaEntity> {
    let (domain, object_id) = id.split_once('.')?;
    let (kind, direction, supported) = match crate::ha::kind_for_domain(domain) {
        Some((k, d)) => (k, d, true),
        None => (0, "plc_to_ha", false),
    };
    Some(HaEntity {
        entity_id: id.to_string(),
        domain: domain.to_string(),
        object_id: object_id.to_string(),
        name: humanize(object_id),
        state: String::new(),
        unit: None,
        device_class: None,
        min: None,
        max: None,
        step: None,
        state_class: None,
        icon: None,
        precision: None,
        options: None,
        kind,
        direction: direction.to_string(),
        supported,
        writable: matches!(kind, 2 | 3 | 4 | 5 | 8 | 9 | 10 | 11),
        import_topic: format!("homeassistant/{domain}/{object_id}/state"),
        suggested_var: crate::ha::ident_from(object_id),
    })
}

fn trunc(s: &str, n: usize) -> String {
    if s.chars().count() > n {
        let t: String = s.chars().take(n.saturating_sub(1)).collect();
        format!("{t}…")
    } else {
        s.to_string()
    }
}
