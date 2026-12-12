//! builtin_fb_layout arms — Home Assistant REST client.
use super::*;

/* FB_HaApi — tplc-ha REST bridge (http:// only).  The builtin
owns a nonblocking HTTP/1.1 exchange over tplc-net so the scan
never blocks: OP 1 = GET /api/states/<entity>, OP 2 = POST
/api/services/<domain>/<service>, OP 3 = POST /api/states/<entity>.
Strings mirror the HA contract (entity id, token, JSON value);
__req/__resp are raw byte arrays because ST strings are
u8-length-capped at 255. */
pub(super) fn arm_fb_ha_api(off: u64, m: &mut Members) -> u64 {
    let mut push = |o: &mut u64, n: &str, t: Type| {
        let a = t.align();
        *o = (*o + a - 1) & !(a - 1);
        m.insert(n.to_string(), (*o, t.clone()));
        *o += t.size();
    };
    let mut off = off;
    let udint = || Type::Int {
        signed: false,
        bits: 32,
    };
    let dint = || Type::Int {
        signed: true,
        bits: 32,
    };
    push(&mut off, "OP", dint());
    push(&mut off, "EXEC", Type::Bool);
    push(&mut off, "BUSY", Type::Bool);
    push(&mut off, "DONE", Type::Bool);
    push(&mut off, "__last_exec", Type::Bool);
    push(&mut off, "ERRID", udint());
    push(&mut off, "HTTPCODE", dint());
    push(&mut off, "HOST", Type::Str { cap: 63 });
    push(&mut off, "PORT", udint());
    push(&mut off, "TIMEOUT", Type::Time);
    push(&mut off, "CYCLE", Type::Time);
    push(&mut off, "TOKEN", Type::Str { cap: 255 });
    push(&mut off, "ENTITY", Type::Str { cap: 63 });
    push(&mut off, "DOMAIN", Type::Str { cap: 31 });
    push(&mut off, "SERVICE", Type::Str { cap: 31 });
    /* VALJSON is the ready-to-embed JSON value: `21.5`,
    `"text"`, `ON`/`OFF` (HA accepts bare on/off). */
    push(&mut off, "VALJSON", Type::Str { cap: 63 });
    /* ATTRS is a raw `"k":"v",...` fragment (no braces). */
    push(&mut off, "ATTRS", Type::Str { cap: 255 });
    push(&mut off, "STATE", Type::Str { cap: 127 });
    push(&mut off, "OUTVALUE", Type::Real { bits: 64 });
    push(&mut off, "OUTBVAL", Type::Bool);
    push(&mut off, "OUTTXT", Type::Str { cap: 127 });
    push(&mut off, "HANDLE", udint());
    push(&mut off, "RESULT", dint());
    push(&mut off, "PHASE", dint());
    push(&mut off, "DEADLINE", Type::Time);
    push(&mut off, "SENT", udint());
    push(&mut off, "RECVD", udint());
    push(&mut off, "__rlen", udint());
    push(&mut off, "__hdrend", dint());
    push(&mut off, "__clen", dint());
    push(&mut off, "__chunked", Type::Bool);
    push(&mut off, "__started", Type::Bool);
    push(&mut off, "__next", Type::Time);
    push(
        &mut off,
        "__resp",
        Type::Array {
            elem: Box::new(Type::Int {
                signed: false,
                bits: 8,
            }),
            lo: 1,
            hi: 2048,
        },
    );
    push(
        &mut off,
        "__req",
        Type::Array {
            elem: Box::new(Type::Int {
                signed: false,
                bits: 8,
            }),
            lo: 1,
            hi: 1024,
        },
    );
    /* WebSocket/event support (appended): OP4 = fire event
    (DOMAIN=event type, ATTRS=JSON body), OP5 = persistent
    /api/websocket subscription -> RXENTITY/RXSTATE + EVENT
    pulse per state_changed. */
    push(&mut off, "PATH", Type::Str { cap: 63 });
    push(&mut off, "RXENTITY", Type::Str { cap: 63 });
    push(&mut off, "RXSTATE", Type::Str { cap: 127 });
    push(&mut off, "EVENT", Type::Bool);
    push(&mut off, "__wsstate", dint());
    push(&mut off, "__wsid", dint());
    push(&mut off, "__consumed", udint());
    push(&mut off, "__frag", udint());
    /* OUTVALUE2 (appended): climate target temperature parsed from
    attributes.temperature — the state string itself is the hvac mode,
    so OUTVALUE cannot carry it. */
    push(&mut off, "OUTVALUE2", Type::Real { bits: 64 });
    off
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ha_api_member_offsets() {
        let mut m = BTreeMap::new();
        let end = arm_fb_ha_api(0, &mut m);
        let off = |n: &str| m.get(n).unwrap().0;
        assert_eq!(off("OP"), 0);
        assert_eq!(off("EXEC"), 4);
        assert_eq!(off("ERRID"), 8);
        assert_eq!(off("HTTPCODE"), 12);
        assert_eq!(off("HOST"), 16);
        assert_eq!(off("PORT"), 144);
        assert_eq!(off("TIMEOUT"), 152);
        assert_eq!(off("CYCLE"), 160);
        assert_eq!(off("TOKEN"), 168);
        assert_eq!(off("ENTITY"), 680);
        assert_eq!(off("DOMAIN"), 808);
        assert_eq!(off("SERVICE"), 872);
        assert_eq!(off("VALJSON"), 936);
        assert_eq!(off("ATTRS"), 1064);
        assert_eq!(off("STATE"), 1576);
        assert_eq!(off("OUTVALUE"), 1832);
        assert_eq!(off("OUTBVAL"), 1840);
        assert_eq!(off("OUTTXT"), 1842);
        assert_eq!(off("HANDLE"), 2100);
        assert_eq!(off("RESULT"), 2104);
        assert_eq!(off("PHASE"), 2108);
        assert_eq!(off("DEADLINE"), 2112);
        assert_eq!(off("SENT"), 2120);
        assert_eq!(off("RECVD"), 2124);
        assert_eq!(off("__rlen"), 2128);
        assert_eq!(off("__hdrend"), 2132);
        assert_eq!(off("__clen"), 2136);
        assert_eq!(off("__chunked"), 2140);
        assert_eq!(off("__started"), 2141);
        assert_eq!(off("__next"), 2144);
        assert_eq!(off("__resp"), 2152);
        assert_eq!(off("__req"), 4200);
        assert_eq!(off("PATH"), 5224);
        assert_eq!(off("RXENTITY"), 5352);
        assert_eq!(off("RXSTATE"), 5480);
        assert_eq!(off("EVENT"), 5736);
        assert_eq!(off("__wsstate"), 5740);
        assert_eq!(off("__wsid"), 5744);
        assert_eq!(off("__consumed"), 5748);
        assert_eq!(off("__frag"), 5752);
        assert_eq!(off("OUTVALUE2"), 5760);
        assert_eq!(end, 5768);
    }
}
