//! tplc-rt builtin FB: Home Assistant REST/API client.
//!
//! FB_HaApi owns a nonblocking HTTP/1.1 exchange over the tplc-net
//! service so the scan never blocks. OP codes:
//!   1 = GET  /api/states/<entity>            (self-rearming poll)
//!   2 = POST /api/services/<domain>/<service>
//!   3 = POST /api/states/<entity>            (state write/readout)
//!   4 = POST /api/events/<domain>            (fire event, body=ATTRS)
//!   5 = persistent /api/websocket subscription (see ws section)
//!
//! http:// only — there is no TLS path in tplc-net. Member offsets are
//! pinned by `tplc_mir::layout::builtin_ha`; keep them in lockstep.
use crate::*;

/* member offsets — lockstep with builtin_ha.rs */
const HA_OP: usize = 0;
const HA_EXEC: usize = 4;
const HA_BUSY: usize = 5;
const HA_DONE: usize = 6;
const HA_LAST_EXEC: usize = 7;
const HA_ERRID: usize = 8;
const HA_HTTPCODE: usize = 12;
const HA_HOST: usize = 16; // str cap63: len@16 data@17
const HA_PORT: usize = 80;
const HA_TIMEOUT: usize = 88;
const HA_CYCLE: usize = 96;
const HA_TOKEN: usize = 104; // str cap255
const HA_ENTITY: usize = 360; // str cap63
const HA_DOMAIN: usize = 424; // str cap31
const HA_SERVICE: usize = 456; // str cap31
const HA_VALJSON: usize = 488; // str cap63
const HA_ATTRS: usize = 552; // str cap255
const HA_STATE: usize = 808; // str cap127
const HA_OUTVALUE: usize = 936;
const HA_OUTBVAL: usize = 944;
const HA_OUTTXT: usize = 946; // str cap127
const HA_HANDLE: usize = 1076;
#[allow(dead_code)]
const HA_RESULT: usize = 1080;
const HA_PHASE: usize = 1084;
const HA_DEADLINE: usize = 1088;
const HA_SENT: usize = 1096;
const HA_RECVD: usize = 1100;
const HA_RLEN: usize = 1104;
const HA_HREND: usize = 1108;
const HA_CLEN: usize = 1112;
const HA_CHUNKED: usize = 1116;
const HA_STARTED: usize = 1117;
const HA_NEXT: usize = 1120;
const HA_RESP: usize = 1128; // byte array 2048
const HA_REQ: usize = 3176; // byte array 1024
/* websocket/event additions */
const HA_PATH: usize = 4200; // str cap63
const HA_RXENTITY: usize = 4264; // str cap63
const HA_RXSTATE: usize = 4328; // str cap127
const HA_EVENT: usize = 4456;
const HA_WSSTATE: usize = 4460;
const HA_WSID: usize = 4464;
const HA_CONSUMED: usize = 4468;
#[allow(dead_code)]
const HA_FRAG: usize = 4472;

const RESP_CAP: usize = 2048;
const REQ_CAP: usize = 1024;

/* ERRID codes */
const ERR_PARAM: u32 = 1;
const ERR_NOSERVICE: u32 = 2;
const ERR_CONNECT: u32 = 3;
const ERR_IO: u32 = 4;
const ERR_TIMEOUT: u32 = 5;
#[allow(dead_code)]
const ERR_PARSE: u32 = 6;
const ERR_HTTP: u32 = 7;
const ERR_BUFFER: u32 = 8;

/* phases */
const PH_CONNECT: i32 = 1;
const PH_SEND: i32 = 2;
const PH_RECV: i32 = 3;

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

#[inline]
unsafe fn at(p: *const u8, i: usize) -> u8 {
    p.add(i).read()
}
#[inline]
fn lower(c: u8) -> u8 {
    if c.is_ascii_uppercase() {
        c + 32
    } else {
        c
    }
}

/// len-prefixed ST string byte length (clamped to cap)
unsafe fn slen(this: *const u8, off: usize, cap: usize) -> usize {
    (at(this, off) as usize).min(cap)
}

/// copy an ST string member into a byte buffer; returns length
unsafe fn scopy(this: *const u8, off: usize, cap: usize, out: *mut u8) -> usize {
    let n = slen(this, off, cap);
    if n > 0 {
        core::ptr::copy_nonoverlapping(this.add(off + 1), out, n);
    }
    n
}

/// write bytes into a len-prefixed ST string member (truncating)
unsafe fn swrite(this: *mut u8, off: usize, cap: usize, src: *const u8, n: usize) {
    let m = n.min(cap);
    *this.add(off) = m as u8;
    if m > 0 {
        core::ptr::copy_nonoverlapping(src, this.add(off + 1), m);
    }
}

/// append bytes to a byte-array region; returns new length or None on overflow
unsafe fn bufcat(base: *mut u8, len: usize, cap: usize, src: *const u8, n: usize) -> Option<usize> {
    if len + n > cap {
        return None;
    }
    core::ptr::copy_nonoverlapping(src, base.add(len), n);
    Some(len + n)
}

unsafe fn matches_ci(a: &[u8], b: &[u8]) -> bool {
    if a.len() != b.len() {
        return false;
    }
    let mut i = 0usize;
    while i < a.len() {
        if lower(at(a.as_ptr(), i)) != lower(at(b.as_ptr(), i)) {
            return false;
        }
        i += 1;
    }
    true
}

/// find `needle` in `hay` starting at `from`
fn find_bytes(hay: *const u8, haylen: usize, needle: &[u8], from: usize) -> i32 {
    if needle.is_empty() || haylen < needle.len() {
        return -1;
    }
    let mut i = from;
    while i + needle.len() <= haylen {
        let mut ok = true;
        let mut j = 0usize;
        while j < needle.len() {
            if unsafe { at(hay, i + j) } != needle[j] {
                ok = false;
                break;
            }
            j += 1;
        }
        if ok {
            return i as i32;
        }
        i += 1;
    }
    -1
}

/// parse decimal integer at buf[*pos], advancing past digits
unsafe fn parse_uint(buf: *const u8, len: usize, pos: &mut usize) -> u32 {
    let mut v: u32 = 0;
    unsafe {
        while *pos < len {
            let c = at(buf, *pos);
            if !c.is_ascii_digit() {
                break;
            }
            v = v.saturating_mul(10).saturating_add((c - b'0') as u32);
            *pos += 1;
        }
    }
    v
}

/// parse a JSON numeric/string state into LREAL; non-numeric -> 0
fn parse_f64(buf: *const u8, len: usize) -> f64 {
    let mut v = 0.0f64;
    let mut neg = false;
    let mut i = 0usize;
    let mut frac = 0.0f64;
    let mut scale = 0.1f64;
    let mut any = false;
    unsafe {
        while i < len {
            let c = at(buf, i);
            if c == b'-' {
                neg = true;
            } else if c == b'.' {
            } else if c.is_ascii_digit() {
                any = true;
                if scale >= 0.05 {
                    // integer part until a dot has been seen — tracked
                    // by scale still being its initial sequence
                }
            }
            i += 1;
        }
        // simple two-pass: integer digits then fraction digits
        i = 0;
        let mut intpart = true;
        while i < len {
            let c = at(buf, i);
            if c == b'.' {
                intpart = false;
            } else if c.is_ascii_digit() {
                if intpart {
                    v = v * 10.0 + (c - b'0') as f64;
                } else {
                    frac += (c - b'0') as f64 * scale;
                    scale *= 0.1;
                }
            }
            i += 1;
        }
    }
    let _ = any;
    if neg {
        -(v + frac)
    } else {
        v + frac
    }
}

/// json_field starting the search at `from` (for nested scoping)
unsafe fn json_field_from(
    buf: *const u8,
    len: usize,
    key: &[u8],
    out: *mut u8,
    cap: usize,
    from: usize,
) -> i32 {
    json_field_scoped(buf, len, key, out, cap, from)
}

/// extract the raw value bytes of `"key"` inside a JSON object slice.
/// handles string values (returns inner bytes) and bare atoms.
/// writes into `out` (cap), returns length or -1.
unsafe fn json_field(buf: *const u8, len: usize, key: &[u8], out: *mut u8, cap: usize) -> i32 {
    json_field_scoped(buf, len, key, out, cap, 0)
}

unsafe fn json_field_scoped(
    buf: *const u8,
    len: usize,
    key: &[u8],
    out: *mut u8,
    cap: usize,
    scope_from: usize,
) -> i32 {
    // build the search pattern "key"
    let mut pat = [0u8; 40];
    if key.len() + 2 > pat.len() {
        return -1;
    }
    pat[0] = b'"';
    core::ptr::copy_nonoverlapping(key.as_ptr(), pat.as_mut_ptr().add(1), key.len());
    pat[key.len() + 1] = b'"';
    let plen = key.len() + 2;
    let from = scope_from;
    loop {
        let hit = find_bytes(buf, len, &pat[..plen], from);
        if hit < 0 {
            return -1;
        }
        let mut i = hit as usize + plen;
        // skip whitespace + colon
        while i < len && (at(buf, i) == b' ' || at(buf, i) == b':' || at(buf, i) == b'\t') {
            i += 1;
        }
        if i >= len {
            return -1;
        }
        let c = at(buf, i);
        if c == b'"' {
            // string value — copy inner bytes, honour backslash escape
            // by skipping the escaped char check (HA state strings are
            // simple; quotes inside states are not a PLC contract)
            i += 1;
            let start = i;
            while i < len && at(buf, i) != b'"' {
                i += 1;
            }
            let n = (i - start).min(cap);
            core::ptr::copy_nonoverlapping(buf.add(start), out, n);
            return n as i32;
        }
        // bare atom: digits, -, ., true/false/null
        let start = i;
        while i < len {
            let ch = at(buf, i);
            if ch == b',' || ch == b'}' || ch == b']' || ch == b' ' || ch == b'\n' || ch == b'\r' {
                break;
            }
            i += 1;
        }
        let n = (i - start).min(cap);
        core::ptr::copy_nonoverlapping(buf.add(start), out, n);
        // ensure we matched a real key, not a nested coincidence — good
        // enough for HA's flat state payloads; advance `from` otherwise
        return n as i32;
    }
}

/* ------------------------------------------------------------------ */
/* request construction                                                */
/* ------------------------------------------------------------------ */

struct ReqW {
    buf: *mut u8,
    len: usize,
    ok: bool,
}
impl ReqW {
    unsafe fn raw(&mut self, s: &[u8]) {
        if !self.ok {
            return;
        }
        if self.len + s.len() > REQ_CAP {
            self.ok = false;
            return;
        }
        core::ptr::copy_nonoverlapping(s.as_ptr(), self.buf.add(self.len), s.len());
        self.len += s.len();
    }
    unsafe fn ststr(&mut self, this: *const u8, off: usize, cap: usize) {
        if !self.ok {
            return;
        }
        let n = slen(this, off, cap);
        if self.len + n > REQ_CAP {
            self.ok = false;
            return;
        }
        if n > 0 {
            core::ptr::copy_nonoverlapping(this.add(off + 1), self.buf.add(self.len), n);
        }
        self.len += n;
    }
    unsafe fn num(&mut self, mut v: u32) {
        let mut tmp = [0u8; 12];
        let mut n = 0usize;
        if v == 0 {
            tmp[0] = b'0';
            n = 1;
        } else {
            while v > 0 {
                tmp[n] = b'0' + (v % 10) as u8;
                n += 1;
                v /= 10;
            }
        }
        // reverse
        let mut rev = [0u8; 12];
        let mut i = 0usize;
        while i < n {
            rev[i] = tmp[n - 1 - i];
            i += 1;
        }
        self.raw(&rev[..n]);
    }
}

/// build the HTTP request for op 1..4 into __req; returns length
unsafe fn build_request(this: *mut u8) -> usize {
    let op = ri32(this.add(HA_OP));
    let mut w = ReqW {
        buf: this.add(HA_REQ),
        len: 0,
        ok: true,
    };

    // ---- body first (into a scratch position after the header room)?
    // simpler: compose body into a temp region at the tail of __req,
    // then assemble header and copy body up. __req is 1024; ATTRS can
    // be 255 + overhead — well within.
    let mut body = [0u8; 400];
    let mut blen = 0usize;
    let bcat = |body: &mut [u8; 400], blen: &mut usize, s: &[u8]| {
        if *blen + s.len() <= body.len() {
            unsafe { core::ptr::copy_nonoverlapping(s.as_ptr(), body.as_mut_ptr().add(*blen), s.len()) };
            *blen += s.len();
        }
    };
    match op {
        2 => {
            // {"entity_id":"<entity>"}
            bcat(&mut body, &mut blen, b"{\"entity_id\":\"");
            let n = slen(this, HA_ENTITY, 63);
            if n > 0 {
                let mut tmp = [0u8; 64];
                core::ptr::copy_nonoverlapping(this.add(HA_ENTITY + 1), tmp.as_mut_ptr(), n);
                bcat(&mut body, &mut blen, &tmp[..n]);
            }
            bcat(&mut body, &mut blen, b"\"}");
        }
        3 => {
            // {"state":<valjson>,"attributes":{<attrs>}}
            bcat(&mut body, &mut blen, b"{\"state\":");
            let n = slen(this, HA_VALJSON, 63);
            if n > 0 {
                let mut tmp = [0u8; 64];
                core::ptr::copy_nonoverlapping(this.add(HA_VALJSON + 1), tmp.as_mut_ptr(), n);
                bcat(&mut body, &mut blen, &tmp[..n]);
            } else {
                bcat(&mut body, &mut blen, b"\"\"");
            }
            bcat(&mut body, &mut blen, b",\"attributes\":{");
            let an = slen(this, HA_ATTRS, 255);
            if an > 0 {
                let mut tmp = [0u8; 256];
                core::ptr::copy_nonoverlapping(this.add(HA_ATTRS + 1), tmp.as_mut_ptr(), an);
                bcat(&mut body, &mut blen, &tmp[..an]);
            }
            bcat(&mut body, &mut blen, b"}}");
        }
        4 => {
            // ATTRS is the raw JSON body ({} when empty)
            let an = slen(this, HA_ATTRS, 255);
            if an > 0 {
                let mut tmp = [0u8; 256];
                core::ptr::copy_nonoverlapping(this.add(HA_ATTRS + 1), tmp.as_mut_ptr(), an);
                bcat(&mut body, &mut blen, &tmp[..an]);
            } else {
                bcat(&mut body, &mut blen, b"{}");
            }
        }
        _ => {}
    }
    let body_len = blen;

    // ---- request line + headers ----
    match op {
        1 => {
            w.raw(b"GET /api/states/");
            w.ststr(this, HA_ENTITY, 63);
        }
        2 => {
            w.raw(b"POST /api/services/");
            w.ststr(this, HA_DOMAIN, 31);
            w.raw(b"/");
            w.ststr(this, HA_SERVICE, 31);
        }
        3 => {
            w.raw(b"POST /api/states/");
            w.ststr(this, HA_ENTITY, 63);
        }
        4 => {
            w.raw(b"POST /api/events/");
            w.ststr(this, HA_DOMAIN, 31);
        }
        _ => {}
    }
    w.raw(b" HTTP/1.1\r\nHost: ");
    w.ststr(this, HA_HOST, 63);
    w.raw(b"\r\nAuthorization: Bearer ");
    w.ststr(this, HA_TOKEN, 255);
    w.raw(b"\r\nAccept: application/json\r\nConnection: close\r\n");
    if body_len > 0 {
        w.raw(b"Content-Type: application/json\r\nContent-Length: ");
        w.num(body_len as u32);
        w.raw(b"\r\n");
    }
    w.raw(b"\r\n");
    if !w.ok {
        return 0;
    }
    // append body
    let mut total = w.len;
    if body_len > 0 {
        match bufcat(this.add(HA_REQ), total, REQ_CAP, body.as_ptr(), body_len) {
            Some(nl) => total = nl,
            None => return 0,
        }
    }
    total
}

/* ------------------------------------------------------------------ */
/* response parsing                                                    */
/* ------------------------------------------------------------------ */

/// locate end of HTTP headers (\r\n\r\n); returns index just past it
fn header_end(buf: *const u8, len: usize) -> i32 {
    let hit = find_bytes(buf, len, b"\r\n\r\n", 0);
    if hit < 0 {
        -1
    } else {
        hit + 4
    }
}

/// parse the status code + header fields once headers are complete
unsafe fn parse_headers(this: *mut u8, hlen: usize) -> bool {
    let buf = this.add(HA_RESP);
    // status line: HTTP/1.1 <code>
    let mut pos = 0usize;
    while pos < hlen && at(buf, pos) != b' ' {
        pos += 1;
    }
    pos += 1;
    let code = parse_uint(buf, hlen, &mut pos) as i32;
    wi32(this.add(HA_HTTPCODE), code);
    // content-length / chunked
    let mut clen: i32 = -1;
    let mut chunked = false;
    let mut line_start = find_bytes(buf, hlen, b"\r\n", 0);
    while line_start >= 0 {
        let ls = line_start as usize + 2;
        let le = find_bytes(buf, hlen, b"\r\n", ls);
        if le < 0 || le as usize == ls {
            break;
        }
        let linelen = le as usize - ls;
        // case-insensitive "content-length:"
        if linelen > 15 {
            let mut is_cl = true;
            let key = b"content-length:";
            let mut k = 0usize;
            while k < key.len() {
                if lower(at(buf, ls + k)) != key[k] {
                    is_cl = false;
                    break;
                }
                k += 1;
            }
            if is_cl {
                let mut vp = ls + key.len();
                while vp < le as usize && at(buf, vp) == b' ' {
                    vp += 1;
                }
                clen = parse_uint(buf, le as usize, &mut vp) as i32;
            }
        }
        if linelen > 25 || linelen >= 17 {
            let key = b"transfer-encoding:";
            let mut is_te = true;
            if linelen > key.len() {
                let mut k = 0usize;
                while k < key.len() {
                    if lower(at(buf, ls + k)) != key[k] {
                        is_te = false;
                        break;
                    }
                    k += 1;
                }
                if is_te {
                    let mut vp = ls + key.len();
                    while vp < le as usize && at(buf, vp) == b' ' {
                        vp += 1;
                    }
                    let vlen = le as usize - vp;
                    if vlen == 7 {
                        let mut chunk = [0u8; 7];
                        core::ptr::copy_nonoverlapping(buf.add(vp), chunk.as_mut_ptr(), 7);
                        if matches_ci(&chunk, b"chunked") {
                            chunked = true;
                        }
                    }
                }
            }
        }
        line_start = le;
    }
    wi32(this.add(HA_CLEN), clen);
    wb(this.add(HA_CHUNKED), chunked);
    true
}

/// body complete? for content-length: recvd >= hdrend + clen.
/// for chunked: scan for terminal 0-length chunk.
unsafe fn body_complete(this: *mut u8) -> i32 {
    let hdrend = ri32(this.add(HA_HREND));
    if hdrend <= 0 {
        return -1;
    }
    let recvd = ru32(this.add(HA_RECVD)) as usize;
    let buf = this.add(HA_RESP);
    if rb(this.add(HA_CHUNKED)) {
        // scan chunks from hdrend: <hexlen>\r\n <data>\r\n ... 0\r\n\r\n
        let mut pos = hdrend as usize;
        loop {
            if pos >= recvd {
                return -1; // need more
            }
            // parse hex length
            let le = find_bytes(buf, recvd, b"\r\n", pos);
            if le < 0 {
                return -1;
            }
            let mut v: usize = 0;
            let mut i = pos;
            while i < le as usize {
                let c = at(buf, i);
                let d = if c.is_ascii_digit() {
                    (c - b'0') as usize
                } else if (b'a'..=b'f').contains(&lower(c)) {
                    (lower(c) - b'a' + 10) as usize
                } else {
                    break;
                };
                v = v * 16 + d;
                i += 1;
            }
            let data_start = le as usize + 2;
            if v == 0 {
                // terminal chunk: need trailing \r\n
                if recvd >= data_start + 2 {
                    return data_start as i32 + 2;
                }
                return -1;
            }
            if recvd < data_start + v + 2 {
                return -1;
            }
            pos = data_start + v + 2;
        }
    }
    let clen = ri32(this.add(HA_CLEN));
    if clen < 0 {
        // no length info: rely on connection close; recv phase handles
        return -2;
    }
    if recvd >= hdrend as usize + clen as usize {
        hdrend + clen
    } else {
        -1
    }
}

/// dechunk the body in place (identity when not chunked); returns body
/// byte range inside __resp as (start,len) in out params
unsafe fn body_range(this: *mut u8, out_start: &mut usize, out_len: &mut usize) {
    let hdrend = ri32(this.add(HA_HREND)) as usize;
    let buf = this.add(HA_RESP);
    if !rb(this.add(HA_CHUNKED)) {
        let clen = ri32(this.add(HA_CLEN));
        let recvd = ru32(this.add(HA_RECVD)) as usize;
        let avail = recvd.saturating_sub(hdrend);
        *out_start = hdrend;
        *out_len = if clen >= 0 { (clen as usize).min(avail) } else { avail };
        return;
    }
    // dechunk in place: compact chunk data downwards
    let recvd = ru32(this.add(HA_RECVD)) as usize;
    let mut pos = hdrend;
    let mut wpos = hdrend;
    loop {
        let le = find_bytes(buf, recvd, b"\r\n", pos);
        if le < 0 {
            break;
        }
        let mut v: usize = 0;
        let mut i = pos;
        while i < le as usize {
            let c = at(buf, i);
            let d = if c.is_ascii_digit() {
                (c - b'0') as usize
            } else if (b'a'..=b'f').contains(&lower(c)) {
                (lower(c) - b'a' + 10) as usize
            } else {
                break;
            };
            v = v * 16 + d;
            i += 1;
        }
        let data_start = le as usize + 2;
        if v == 0 {
            break;
        }
        if data_start + v > recvd {
            break;
        }
        if wpos != data_start {
            core::ptr::copy(buf.add(data_start), buf.add(wpos), v);
        }
        wpos += v;
        pos = data_start + v + 2;
    }
    *out_start = hdrend;
    *out_len = wpos - hdrend;
}

/// extract state/values from the body of a GET /api/states response
unsafe fn extract_state(this: *mut u8, start: usize, len: usize) {
    let buf = this.add(HA_RESP).add(start);
    let mut valbuf = [0u8; 128];
    let n = json_field(buf, len, b"state", valbuf.as_mut_ptr(), 127);
    if n < 0 {
        swrite(this, HA_STATE, 127, valbuf.as_ptr(), 0);
        return;
    }
    let n = n as usize;
    swrite(this, HA_STATE, 127, valbuf.as_ptr(), n);
    swrite(this, HA_OUTTXT, 127, valbuf.as_ptr(), n);
    // numeric value
    let f = parse_f64(valbuf.as_ptr(), n);
    (this.add(HA_OUTVALUE) as *mut f64).write_unaligned(f);
    // boolean interpretation
    let mut onoff = false;
    if n == 2 {
        onoff = lower(valbuf[0]) == b'o' && lower(valbuf[1]) == b'n';
    } else if n == 4 {
        onoff = (lower(valbuf[0]) == b't' && lower(valbuf[1]) == b'r')
            || (lower(valbuf[0]) == b'o' && lower(valbuf[1]) == b'p');
    } else if n == 1 {
        onoff = valbuf[0] == b'1';
    } else if n == 6 {
        onoff = lower(valbuf[0]) == b'l'; // locked
    }
    wb(this.add(HA_OUTBVAL), onoff);
}

/* ------------------------------------------------------------------ */
/* FB entry                                                            */
/* ------------------------------------------------------------------ */

unsafe fn close_handle(net: *const u8, this: *mut u8) {
    let h = ru32(this.add(HA_HANDLE));
    if h != 0 && !net.is_null() {
        let f: FNetClose = core::mem::transmute(netfn(net, NET_TCP_CLOSE));
        f(net, h);
        wu32(this.add(HA_HANDLE), 0);
    }
}

unsafe fn fail(net: *const u8, this: *mut u8, code: u32) {
    close_handle(net, this);
    wb(this.add(HA_BUSY), false);
    wb(this.add(HA_DONE), true);
    wu32(this.add(HA_ERRID), code);
    wi32(this.add(HA_PHASE), 0);
}

unsafe fn succeed(net: *const u8, this: *mut u8, now: i64) {
    close_handle(net, this);
    wb(this.add(HA_BUSY), false);
    wb(this.add(HA_DONE), true);
    wi32(this.add(HA_PHASE), 0);
    // arm the self-retrigger for polling reads
    if ri32(this.add(HA_OP)) == 1 {
        let cyc = ri(this.add(HA_CYCLE));
        let period = if cyc > 0 { cyc } else { 1_000_000_000 };
        wb(this.add(HA_STARTED), true);
        wi(this.add(HA_NEXT), now.saturating_add(period));
    }
}

/// `__tplc_rt_FB_HaApi` — Home Assistant REST exchange.
/// # Safety
/// `this` must point at a valid instance block of the documented
/// layout; `ctx` at a live `TplcCtx`.
#[no_mangle]
pub unsafe extern "C" fn __tplc_rt_FB_HaApi(this: *mut u8, ctx: *mut u8) -> i32 {
    let now = now_ns(ctx);
    let op = ri32(this.add(HA_OP));
    let exec = rb(this.add(HA_EXEC));
    let last = rb(this.add(HA_LAST_EXEC));
    wb(this.add(HA_LAST_EXEC), exec);

    if op == 5 {
        let net5 = net_service(ctx);
        if net5.is_null() {
            wu32(this.add(HA_ERRID), ERR_NOSERVICE);
            return 0;
        }
        return ha_ws(this, ctx, now);
    }
    ha_rest(this, ctx, now, op, exec, last)
}

/* ------------------------------------------------------------------ */
/* OP1-4 — REST over the tplc-http service (libcurl via tplc-netd)     */
/* ------------------------------------------------------------------ */

/// service-flavoured terminal helpers — no raw net handle involved
unsafe fn svc_fail(this: *mut u8, code: u32) {
    wb(this.add(HA_BUSY), false);
    wb(this.add(HA_DONE), true);
    wu32(this.add(HA_HANDLE), 0);
    wu32(this.add(HA_ERRID), code);
    wi32(this.add(HA_PHASE), 0);
}

unsafe fn svc_succeed(this: *mut u8, now: i64) {
    wb(this.add(HA_BUSY), false);
    wb(this.add(HA_DONE), true);
    wu32(this.add(HA_HANDLE), 0);
    wi32(this.add(HA_PHASE), 0);
    if ri32(this.add(HA_OP)) == 1 {
        let cyc = ri(this.add(HA_CYCLE));
        let period = if cyc > 0 { cyc } else { 1_000_000_000 };
        wb(this.add(HA_STARTED), true);
        wi(this.add(HA_NEXT), now.saturating_add(period));
    }
}

/// compose the JSON request body for ops 2-4 into `out`; returns len
unsafe fn ha_body(this: *mut u8, op: i32, out: *mut u8, cap: usize) -> usize {
    let mut len = 0usize;
    let cat = |out: *mut u8, len: &mut usize, cap: usize, s: &[u8]| {
        if *len + s.len() <= cap {
            core::ptr::copy_nonoverlapping(s.as_ptr(), out.add(*len), s.len());
            *len += s.len();
        }
    };
    match op {
        2 => {
            cat(out, &mut len, cap, b"{\"entity_id\":\"");
            let n = slen(this, HA_ENTITY, 63);
            if n > 0 {
                let mut t = [0u8; 64];
                core::ptr::copy_nonoverlapping(this.add(HA_ENTITY + 1), t.as_mut_ptr(), n);
                let slice = core::slice::from_raw_parts(t.as_ptr(), n);
                cat(out, &mut len, cap, slice);
            }
            cat(out, &mut len, cap, b"\"}");
        }
        3 => {
            cat(out, &mut len, cap, b"{\"state\":");
            let n = slen(this, HA_VALJSON, 63);
            if n > 0 {
                let mut t = [0u8; 64];
                core::ptr::copy_nonoverlapping(this.add(HA_VALJSON + 1), t.as_mut_ptr(), n);
                let slice = core::slice::from_raw_parts(t.as_ptr(), n);
                cat(out, &mut len, cap, slice);
            } else {
                cat(out, &mut len, cap, b"\"\"");
            }
            cat(out, &mut len, cap, b",\"attributes\":{");
            let an = slen(this, HA_ATTRS, 255);
            if an > 0 {
                let mut t = [0u8; 256];
                core::ptr::copy_nonoverlapping(this.add(HA_ATTRS + 1), t.as_mut_ptr(), an);
                let slice = core::slice::from_raw_parts(t.as_ptr(), an);
                cat(out, &mut len, cap, slice);
            }
            cat(out, &mut len, cap, b"}}");
        }
        4 => {
            let an = slen(this, HA_ATTRS, 255);
            if an > 0 {
                let mut t = [0u8; 256];
                core::ptr::copy_nonoverlapping(this.add(HA_ATTRS + 1), t.as_mut_ptr(), an);
                let slice = core::slice::from_raw_parts(t.as_ptr(), an);
                cat(out, &mut len, cap, slice);
            } else {
                cat(out, &mut len, cap, b"{}");
            }
        }
        _ => {}
    }
    len
}

/// REST path for ops 1-4 — tplc-http service transactions.
unsafe fn ha_rest(this: *mut u8, ctx: *mut u8, now: i64, op: i32, exec: bool, last: bool) -> i32 {
    if !rb(this.add(HA_BUSY)) {
        let mut start = false;
        if op >= 2 && op <= 4 {
            if exec && !last {
                start = true;
            }
        } else if op == 1 {
            let started = rb(this.add(HA_STARTED));
            let next = ri(this.add(HA_NEXT));
            if exec && !last {
                start = true;
            } else if !started {
                start = true;
            } else if now >= next {
                start = true;
            }
        }
        if !start {
            return 0;
        }
        if op < 1 || op > 4 {
            wu32(this.add(HA_ERRID), ERR_PARAM);
            wb(this.add(HA_DONE), true);
            return 0;
        }
        let svc = http_service(ctx);
        if svc.is_null() {
            wu32(this.add(HA_ERRID), ERR_NOSERVICE);
            wb(this.add(HA_DONE), true);
            return 0;
        }

        /* ---- compose URL: HOST may carry a scheme (https://…)
           for TLS endpoints; otherwise http://HOST:PORT ---- */
        let mut url = [0u8; 256];
        let mut ul = 0usize;
        let hn = slen(this, HA_HOST, 63);
        let mut hbuf = [0u8; 64];
        core::ptr::copy_nonoverlapping(this.add(HA_HOST + 1), hbuf.as_mut_ptr(), hn);
        let has_scheme = hn >= 3 && {
            let hs = core::slice::from_raw_parts(hbuf.as_ptr(), hn);
            hs.windows(3).any(|w| w == b"://")
        };
        if hn == 0 {
            wu32(this.add(HA_ERRID), ERR_PARAM);
            wb(this.add(HA_DONE), true);
            return 0;
        }
        let ucat = |url: &mut [u8; 256], ul: &mut usize, s: &[u8]| {
            if *ul + s.len() < url.len() {
                core::ptr::copy_nonoverlapping(s.as_ptr(), url.as_mut_ptr().add(*ul), s.len());
                *ul += s.len();
            }
        };
        if has_scheme {
            ucat(&mut url, &mut ul, &hbuf[..hn]);
        } else {
            ucat(&mut url, &mut ul, b"http://");
            ucat(&mut url, &mut ul, &hbuf[..hn]);
            ucat(&mut url, &mut ul, b":");
            let mut pb = [0u8; 8];
            let mut port = ru32(this.add(HA_PORT));
            if port == 0 {
                port = 8123;
            }
            let mut pl = 0usize;
            let mut digits = [0u8; 8];
            let mut v = port;
            let mut nd = 0usize;
            while v > 0 && nd < 8 {
                digits[nd] = b'0' + (v % 10) as u8;
                v /= 10;
                nd += 1;
            }
            while nd > 0 {
                nd -= 1;
                pb[pl] = digits[nd];
                pl += 1;
            }
            ucat(&mut url, &mut ul, &pb[..pl]);
        }
        match op {
            1 => {
                ucat(&mut url, &mut ul, b"/api/states/");
                let n = slen(this, HA_ENTITY, 63);
                let mut t = [0u8; 64];
                core::ptr::copy_nonoverlapping(this.add(HA_ENTITY + 1), t.as_mut_ptr(), n);
                ucat(&mut url, &mut ul, &t[..n]);
            }
            2 => {
                ucat(&mut url, &mut ul, b"/api/services/");
                let n = slen(this, HA_DOMAIN, 31);
                let mut t = [0u8; 32];
                core::ptr::copy_nonoverlapping(this.add(HA_DOMAIN + 1), t.as_mut_ptr(), n);
                ucat(&mut url, &mut ul, &t[..n]);
                ucat(&mut url, &mut ul, b"/");
                let n2 = slen(this, HA_SERVICE, 31);
                core::ptr::copy_nonoverlapping(this.add(HA_SERVICE + 1), t.as_mut_ptr(), n2);
                ucat(&mut url, &mut ul, &t[..n2]);
            }
            3 => {
                ucat(&mut url, &mut ul, b"/api/states/");
                let n = slen(this, HA_ENTITY, 63);
                let mut t = [0u8; 64];
                core::ptr::copy_nonoverlapping(this.add(HA_ENTITY + 1), t.as_mut_ptr(), n);
                ucat(&mut url, &mut ul, &t[..n]);
            }
            4 => {
                ucat(&mut url, &mut ul, b"/api/events/");
                let n = slen(this, HA_DOMAIN, 31);
                let mut t = [0u8; 32];
                core::ptr::copy_nonoverlapping(this.add(HA_DOMAIN + 1), t.as_mut_ptr(), n);
                ucat(&mut url, &mut ul, &t[..n]);
            }
            _ => {}
        }

        /* ---- headers: auth + accept (+ content-type on posts) ---- */
        let mut hdrs = [0u8; 1024];
        let mut hl = 0usize;
        let hcat = |hdrs: &mut [u8; 1024], hl: &mut usize, s: &[u8]| {
            if *hl + s.len() < hdrs.len() {
                core::ptr::copy_nonoverlapping(s.as_ptr(), hdrs.as_mut_ptr().add(*hl), s.len());
                *hl += s.len();
            }
        };
        hcat(&mut hdrs, &mut hl, b"Authorization: Bearer ");
        let tn = slen(this, HA_TOKEN, 255);
        if tn > 0 {
            let mut t = [0u8; 256];
            core::ptr::copy_nonoverlapping(this.add(HA_TOKEN + 1), t.as_mut_ptr(), tn);
            hcat(&mut hdrs, &mut hl, &t[..tn]);
        }
        hcat(&mut hdrs, &mut hl, b"\r\nAccept: application/json\r\n");
        if op >= 2 {
            hcat(&mut hdrs, &mut hl, b"Content-Type: application/json\r\n");
        }

        /* ---- marshal TplcHttpReq (ABI v1, 1336 bytes) ---- */
        let mut req = [0u8; 1336];
        let verb: &[u8] = if op == 1 { b"GET" } else { b"POST" };
        core::ptr::copy_nonoverlapping(verb.as_ptr(), req.as_mut_ptr(), verb.len());
        core::ptr::copy_nonoverlapping(url.as_ptr(), req.as_mut_ptr().add(8), ul);
        core::ptr::copy_nonoverlapping(hdrs.as_ptr(), req.as_mut_ptr().add(264), hl);
        let body_len = if op >= 2 { ha_body(this, op, this.add(HA_REQ), REQ_CAP) } else { 0 };
        core::ptr::copy_nonoverlapping(
            if body_len > 0 { 1u32 } else { 0u32 }.to_le_bytes().as_ptr(),
            req.as_mut_ptr().add(1288),
            4,
        );
        let tns = ri(this.add(HA_TIMEOUT));
        let tms = if tns > 0 { (tns / 1_000_000) as u32 } else { 5000 };
        core::ptr::copy_nonoverlapping(tms.to_le_bytes().as_ptr(), req.as_mut_ptr().add(1292), 4);

        let mut h: u32 = 0;
        let f: FHttpBegin = core::mem::transmute(httpfn(svc, HTTP_SVC_BEGIN));
        if f(svc, req.as_ptr(), &mut h) != 0 {
            wu32(this.add(HA_ERRID), ERR_IO);
            wb(this.add(HA_DONE), true);
            return 0;
        }
        wu32(this.add(HA_HANDLE), h);
        wu32(this.add(HA_RLEN), body_len as u32);
        wu32(this.add(HA_RECVD), 0);
        wi32(this.add(HA_HTTPCODE), 0);
        wu32(this.add(HA_ERRID), 0);
        wb(this.add(HA_DONE), false);
        wb(this.add(HA_BUSY), true);
        wi32(this.add(HA_PHASE), 1);

        /* small bodies go out in one feed immediately */
        if body_len > 0 {
            let ff: FHttpFeed = core::mem::transmute(httpfn(svc, HTTP_SVC_FEED));
            ff(svc, h, this.add(HA_REQ), body_len as u32);
        }
        let fg: FHttpFeedFinish = core::mem::transmute(httpfn(svc, HTTP_SVC_FEED_FINISH));
        fg(svc, h);
        return 0;
    }

    /* ---- busy: poll the transaction, accumulate body into __resp ---- */
    let svc = http_service(ctx);
    if svc.is_null() {
        svc_fail(this, ERR_NOSERVICE);
        return 0;
    }
    let h = ru32(this.add(HA_HANDLE));
    let recvd = ru32(this.add(HA_RECVD)) as usize;
    let mut info = [0u8; 64];
    let mut hdrsink = [0u8; 16];
    let room = RESP_CAP.saturating_sub(recvd);
    let fp: FHttpPoll = core::mem::transmute(httpfn(svc, HTTP_SVC_POLL));
    let rc = fp(
        svc,
        h,
        info.as_mut_ptr(),
        hdrsink.as_mut_ptr(),
        16,
        this.add(HA_RESP).add(recvd),
        room as u32,
    );
    if rc != 0 {
        svc_fail(this, ERR_IO);
        return 0;
    }
    let chunk = ru32(info.as_ptr().add(24)) as usize;
    if chunk > 0 {
        wu32(this.add(HA_RECVD), (recvd + chunk) as u32);
    }
    let status = ri32(info.as_ptr());
    if status == 0 || status == 5 {
        /* PENDING or MORE (body still streaming) — not terminal */
        return 0;
    }
    /* terminal */
    let code = ri32(info.as_ptr().add(8));
    wi32(this.add(HA_HTTPCODE), code);
    if status == 3 {
        svc_fail(this, ERR_TIMEOUT);
        return 0;
    }
    if status == 4 {
        svc_fail(this, ERR_CONNECT);
        return 0;
    }
    /* status 1/2: response arrived — parse body for reads */
    if code < 200 || code >= 300 {
        wu32(this.add(HA_ERRID), ERR_HTTP);
    }
    if op == 1 && code >= 200 && code < 300 {
        let len = ru32(this.add(HA_RECVD)) as usize;
        extract_state(this, 0, len);
    }
    svc_succeed(this, now);
    0
}

/// parse the finished response body for OP1 reads
unsafe fn finish(this: *mut u8) {
    if ri32(this.add(HA_OP)) != 1 {
        return;
    }
    let code = ri32(this.add(HA_HTTPCODE));
    if code < 200 || code >= 300 {
        return;
    }
    let mut start = 0usize;
    let mut len = 0usize;
    body_range(this, &mut start, &mut len);
    if len == 0 {
        return;
    }
    extract_state(this, start, len);
}

/* ------------------------------------------------------------------ */
/* OP5 — persistent /api/websocket subscription                        */
/* ------------------------------------------------------------------ */

/* tplc-ws service access — the vtable is the out-of-sandbox
   transport; layout mirrors include/tplc/tplc_ws.h */
pub(crate) const WS_SVC_CONNECT: usize = 16;
pub(crate) const WS_SVC_INFO: usize = 24;
pub(crate) const WS_SVC_SEND: usize = 32;
pub(crate) const WS_SVC_RECV: usize = 40;
#[allow(dead_code)]
pub(crate) const WS_SVC_CLOSE: usize = 48;
pub(crate) const WS_SVC_ABORT: usize = 56;

pub(crate) unsafe fn ws_service(ctx: *const u8) -> *const u8 {
    let svcs = (ctx.add(CTX_SVC) as *const *const u8).read();
    if svcs.is_null() {
        return core::ptr::null();
    }
    let host = (svcs.add(SVC_HOST) as *const *mut u8).read();
    let gs = core::mem::transmute::<usize, unsafe extern "C" fn(*mut u8, *const u8, u32) -> *mut u8>(
        (svcs.add(SVC_GET_SERVICE) as *const usize).read(),
    );
    gs(host, c"tplc-ws".as_ptr() as *const u8, 7) as *const u8
}

#[inline]
pub(crate) unsafe fn wsfn(svc: *const u8, off: usize) -> usize {
    (svc.add(off) as *const usize).read()
}

pub(crate) type FWsConnect = unsafe extern "C" fn(*const u8, *const u8, *const u8, u32, *mut u32) -> i32;
pub(crate) type FWsInfo = unsafe extern "C" fn(*const u8, u32, *mut u8) -> i32;
pub(crate) type FWsSend = unsafe extern "C" fn(*const u8, u32, u32, *const u8, u32) -> i32;
pub(crate) type FWsRecv = unsafe extern "C" fn(*const u8, u32, *mut u32, *mut u8, u32, *mut u32) -> i32;
pub(crate) type FWsAbort = unsafe extern "C" fn(*const u8, u32) -> i32;

/// ws teardown through the service — mirrors ws_fail but drops the
/// tplc-ws handle instead of a raw net handle.
unsafe fn ws_fail_svc(this: *mut u8, svc: *const u8, now: i64, code: u32) {
    let h = ru32(this.add(HA_HANDLE));
    if h != 0 && !svc.is_null() {
        let f: FWsAbort = core::mem::transmute(wsfn(svc, WS_SVC_ABORT));
        f(svc, h);
        wu32(this.add(HA_HANDLE), 0);
    }
    wi32(this.add(HA_WSSTATE), WS_IDLE);
    wb(this.add(HA_BUSY), false);
    wu32(this.add(HA_ERRID), code);
    /* reconnect backoff: idle for a cycle before re-arming */
    wi(this.add(HA_NEXT), now.saturating_add(2_000_000_000));
}

/* ws states */
const WS_IDLE: i32 = 0;
const WS_CONNECT: i32 = 1;
const WS_UPGRADE_SEND: i32 = 2;
const WS_UPGRADE_RECV: i32 = 3;
const WS_AUTH_SEND: i32 = 4;
const WS_AUTH_RECV: i32 = 5;
const WS_SUB_SEND: i32 = 6;
const WS_SUB_RECV: i32 = 7;
const WS_STREAM: i32 = 8;

/// encode a masked client text frame into __req; returns total len
unsafe fn ws_encode_text(this: *mut u8, payload: *const u8, plen: usize) -> usize {
    let buf = this.add(HA_REQ);
    let mut hdrlen = 2usize;
    if plen >= 126 && plen < 65536 {
        hdrlen += 2;
    } else if plen >= 65536 {
        hdrlen += 8;
    }
    hdrlen += 4; // mask key
    if hdrlen + plen > REQ_CAP {
        return 0;
    }
    buf.write(0x81);
    let mut o = 2usize;
    if plen < 126 {
        buf.add(1).write(0x80 | plen as u8);
    } else if plen < 65536 {
        buf.add(1).write(0x80 | 126);
        buf.add(2).write((plen >> 8) as u8);
        buf.add(3).write(plen as u8);
        o = 4;
    } else {
        buf.add(1).write(0x80 | 127);
        let mut i = 0usize;
        while i < 8 {
            buf.add(2 + i).write((plen >> ((7 - i) * 8)) as u8);
            i += 1;
        }
        o = 10;
    }
    let mask = [0xA5u8, 0x5A, 0xA5, 0x5A];
    core::ptr::copy_nonoverlapping(mask.as_ptr(), buf.add(o), 4);
    o += 4;
    let mut i = 0usize;
    while i < plen {
        let b = payload.add(i).read() ^ mask[i % 4];
        buf.add(o + i).write(b);
        i += 1;
    }
    o + plen
}

/// nonblocking send of the encoded frame in __req (len in RLEN).
/// returns 0 when fully sent, -7 pending, -1 io error
unsafe fn ws_flush(this: *mut u8, net: *const u8) -> i32 {
    let total = ru32(this.add(HA_RLEN)) as usize;
    let mut sent = ru32(this.add(HA_SENT)) as usize;
    let f: FNetSend = core::mem::transmute(netfn(net, NET_TCP_SEND));
    let mut it = 0;
    while it < 8 && sent < total {
        let mut done: u32 = 0;
        match f(
            net,
            ru32(this.add(HA_HANDLE)),
            this.add(HA_REQ).add(sent),
            (total - sent) as u32,
            &mut done,
        ) {
            0 => {
                sent += done as usize;
                if done == 0 {
                    break;
                }
            }
            -7 => break,
            _e => return -1,
        }
        it += 1;
    }
    wu32(this.add(HA_SENT), sent as u32);
    if sent >= total {
        0
    } else {
        -7
    }
}

/// pull more bytes into __resp after the consumed watermark.
/// returns bytes newly added, or -1 on io error
unsafe fn ws_fill(this: *mut u8, net: *const u8) -> i32 {
    // compact consumed bytes first
    let consumed = ru32(this.add(HA_CONSUMED)) as usize;
    let recvd = ru32(this.add(HA_RECVD)) as usize;
    if consumed > 0 {
        let live = recvd - consumed;
        core::ptr::copy(
            this.add(HA_RESP).add(consumed),
            this.add(HA_RESP),
            live,
        );
        wu32(this.add(HA_RECVD), live as u32);
        wu32(this.add(HA_CONSUMED), 0);
    }
    let recvd = ru32(this.add(HA_RECVD)) as usize;
    if recvd >= RESP_CAP {
        return -2; // frame too large for buffer
    }
    let mut done: u32 = 0;
    let f: FNetRecv = core::mem::transmute(netfn(net, NET_TCP_RECV));
    match f(
        net,
        ru32(this.add(HA_HANDLE)),
        this.add(HA_RESP).add(recvd),
        (RESP_CAP - recvd) as u32,
        &mut done,
    ) {
        0 => {
            wu32(this.add(HA_RECVD), (recvd + done as usize) as u32);
            done as i32
        }
        -7 => 0,
        _e => -1,
    }
}

/// one websocket frame at resp[consumed..]: returns (opcode, payload_off,
/// payload_len, frame_len) or None when incomplete
unsafe fn ws_frame(this: *const u8) -> Option<(u8, usize, usize, usize)> {
    let base = ru32(this.add(HA_CONSUMED)) as usize;
    let recvd = ru32(this.add(HA_RECVD)) as usize;
    let live = recvd - base;
    if live < 2 {
        return None;
    }
    let buf = this.add(HA_RESP).add(base);
    let b0 = at(buf, 0);
    let b1 = at(buf, 1);
    let opcode = b0 & 0x0F;
    let masked = b1 & 0x80 != 0;
    let mut len = (b1 & 0x7F) as usize;
    let mut hdrlen = 2usize;
    if len == 126 {
        if live < 4 {
            return None;
        }
        len = ((at(buf, 2) as usize) << 8) | at(buf, 3) as usize;
        hdrlen = 4;
    } else if len == 127 {
        if live < 10 {
            return None;
        }
        len = 0;
        let mut i = 0usize;
        while i < 8 {
            len = (len << 8) | at(buf, 2 + i) as usize;
            i += 1;
        }
        hdrlen = 10;
    }
    if masked {
        hdrlen += 4;
    }
    if live < hdrlen + len {
        return None;
    }
    Some((opcode, hdrlen, len, hdrlen + len))
}

/// process a text frame payload: state_changed -> outputs + EVENT pulse
unsafe fn ws_event(this: *mut u8, payload: *const u8, plen: usize) {
    let mut tbuf = [0u8; 16];
    let tn = json_field(payload, plen, b"type", tbuf.as_mut_ptr(), 15);
    if tn != 5 || !matches_ci(&tbuf[..5], b"event") {
        return;
    }
    // scope to new_state so old_state's values don't win
    let nspos = find_bytes(payload, plen, b"\"new_state\"", 0);
    if nspos < 0 {
        return;
    }
    let ns = nspos as usize;
    let mut ent = [0u8; 64];
    let en = json_field_from(payload, plen, b"entity_id", ent.as_mut_ptr(), 63, ns);
    if en <= 0 {
        return;
    }
    let en = en as usize;
    let mut st = [0u8; 128];
    let sn = json_field_from(payload, plen, b"state", st.as_mut_ptr(), 127, ns);
    if sn < 0 {
        return;
    }
    let sn = sn as usize;
    swrite(this, HA_RXENTITY, 63, ent.as_ptr(), en);
    swrite(this, HA_RXSTATE, 127, st.as_ptr(), sn);
    wb(this.add(HA_EVENT), true);
    // mirror into the OUT* outputs when ENTITY is empty or matches
    let fnlen = slen(this, HA_ENTITY, 63);
    let mut matches = fnlen == 0;
    if !matches && fnlen == en {
        matches = true;
        let mut i = 0usize;
        while i < en {
            if at(this.add(HA_ENTITY + 1), i) != ent[i] {
                matches = false;
                break;
            }
            i += 1;
        }
    }
    if matches {
        swrite(this, HA_STATE, 127, st.as_ptr(), sn);
        swrite(this, HA_OUTTXT, 127, st.as_ptr(), sn);
        let f = parse_f64(st.as_ptr(), sn);
        (this.add(HA_OUTVALUE) as *mut f64).write_unaligned(f);
        let mut onoff = false;
        if sn == 2 {
            onoff = lower(st[0]) == b'o' && lower(st[1]) == b'n';
        } else if sn == 4 {
            onoff = (lower(st[0]) == b't' && lower(st[1]) == b'r')
                || (lower(st[0]) == b'o' && lower(st[1]) == b'p');
        } else if sn == 1 {
            onoff = st[0] == b'1';
        } else if sn == 6 {
            onoff = lower(st[0]) == b'l';
        }
        wb(this.add(HA_OUTBVAL), onoff);
    }
}

/// reply to a ping frame with a pong (best effort, masked)
unsafe fn ws_pong(this: *mut u8, net: *const u8, payload: *const u8, plen: usize) {
    // pong: opcode 0xA; reuse encode scratch only when idle — build
    // directly since a flush may be mid-flight; pings are rare and
    // small, so a best-effort single send is acceptable
    let mut frame = [0u8; 132];
    if plen + 6 > frame.len() {
        return;
    }
    frame[0] = 0x8A;
    frame[1] = 0x80 | plen as u8;
    let mask = [0xA5u8, 0x5A, 0xA5, 0x5A];
    frame[2] = mask[0];
    frame[3] = mask[1];
    frame[4] = mask[2];
    frame[5] = mask[3];
    let mut i = 0usize;
    while i < plen {
        frame[6 + i] = payload.add(i).read() ^ mask[i % 4];
        i += 1;
    }
    let f: FNetSend = core::mem::transmute(netfn(net, NET_TCP_SEND));
    let mut done: u32 = 0;
    f(
        net,
        ru32(this.add(HA_HANDLE)),
        frame.as_ptr(),
        (6 + plen) as u32,
        &mut done,
    );
}

/// teardown with error code; retry arming happens via __next backoff
unsafe fn ws_fail(this: *mut u8, net: *const u8, now: i64, code: u32) {
    close_handle(net, this);
    wi32(this.add(HA_WSSTATE), WS_IDLE);
    wb(this.add(HA_BUSY), false);
    wu32(this.add(HA_ERRID), code);
    wi(this.add(HA_NEXT), now.saturating_add(2_000_000_000));
}

/// OP5 driver — level-triggered: EXEC high maintains the subscription.
unsafe fn ha_ws(this: *mut u8, ctx: *mut u8, now: i64) -> i32 {
    /* out-of-sandbox websocket transport: the whole RFC6455 layer
       (upgrade, framing, ping/pong, TLS) lives in tplc-netd — this
       state machine carries only the HA protocol: auth, subscribe,
       event extraction.  `net` is unused now (kept for the shared
       signature). */
    wb(this.add(HA_EVENT), false);
    let exec = rb(this.add(HA_EXEC));
    let wsst = ri32(this.add(HA_WSSTATE));

    let svc = ws_service(ctx);
    if svc.is_null() {
        wu32(this.add(HA_ERRID), ERR_NOSERVICE);
        return 0;
    }

    if !exec {
        if wsst != WS_IDLE {
            let h = ru32(this.add(HA_HANDLE));
            if h != 0 {
                let f: FWsAbort = core::mem::transmute(wsfn(svc, WS_SVC_ABORT));
                f(svc, h);
                wu32(this.add(HA_HANDLE), 0);
            }
            wi32(this.add(HA_WSSTATE), WS_IDLE);
            wb(this.add(HA_BUSY), false);
        }
        return 0;
    }

    if wsst == WS_IDLE {
        if now < ri(this.add(HA_NEXT)) {
            return 0; // backoff
        }
        wu32(this.add(HA_ERRID), 0);
        /* compose the ws url: PATH overrides the suffix, HOST may
           carry a scheme for wss endpoints */
        let mut url = [0u8; 256];
        let mut ul = 0usize;
        let hn = slen(this, HA_HOST, 63);
        if hn == 0 {
            wu32(this.add(HA_ERRID), ERR_PARAM);
            wi(this.add(HA_NEXT), now.saturating_add(5_000_000_000));
            return 0;
        }
        let mut hbuf = [0u8; 64];
        core::ptr::copy_nonoverlapping(this.add(HA_HOST + 1), hbuf.as_mut_ptr(), hn);
        let has_scheme = hn >= 3 && {
            let hs = core::slice::from_raw_parts(hbuf.as_ptr(), hn);
            hs.windows(3).any(|w| w == b"://")
        };
        let ucat = |url: &mut [u8; 256], ul: &mut usize, s: &[u8]| {
            if *ul + s.len() < url.len() {
                core::ptr::copy_nonoverlapping(s.as_ptr(), url.as_mut_ptr().add(*ul), s.len());
                *ul += s.len();
            }
        };
        if has_scheme {
            ucat(&mut url, &mut ul, &hbuf[..hn]);
        } else {
            ucat(&mut url, &mut ul, b"ws://");
            ucat(&mut url, &mut ul, &hbuf[..hn]);
            ucat(&mut url, &mut ul, b":");
            let mut port = ru32(this.add(HA_PORT));
            if port == 0 {
                port = 8123;
            }
            let mut digits = [0u8; 8];
            let mut nd = 0usize;
            let mut v = port;
            while v > 0 && nd < 8 {
                digits[nd] = b'0' + (v % 10) as u8;
                v /= 10;
                nd += 1;
            }
            let mut pb = [0u8; 8];
            let mut pl2 = 0usize;
            while nd > 0 {
                nd -= 1;
                pb[pl2] = digits[nd];
                pl2 += 1;
            }
            ucat(&mut url, &mut ul, &pb[..pl2]);
        }
        let pln = slen(this, HA_PATH, 63);
        if pln > 0 {
            let mut t = [0u8; 64];
            core::ptr::copy_nonoverlapping(this.add(HA_PATH + 1), t.as_mut_ptr(), pln);
            ucat(&mut url, &mut ul, &t[..pln]);
        } else {
            ucat(&mut url, &mut ul, b"/api/websocket");
        }

        let tns = ri(this.add(HA_TIMEOUT));
        let tms = if tns > 0 { (tns / 1_000_000) as u32 } else { 5000 };
        let mut out: u32 = 0;
        let f: FWsConnect = core::mem::transmute(wsfn(svc, WS_SVC_CONNECT));
        let rc = f(svc, url.as_ptr(), core::ptr::null(), tms, &mut out);
        if rc != 0 {
            wu32(this.add(HA_ERRID), ERR_CONNECT);
            wi(this.add(HA_NEXT), now.saturating_add(2_000_000_000));
            return 0;
        }
        wu32(this.add(HA_HANDLE), out);
        wi32(this.add(HA_WSSTATE), WS_CONNECT);
        wb(this.add(HA_BUSY), true);
        wi(
            this.add(HA_DEADLINE),
            now.saturating_add(if tns > 0 { tns } else { 5_000_000_000 }),
        );
        return 0;
    }

    /* setup-phase deadline */
    if wsst != WS_STREAM && now > ri(this.add(HA_DEADLINE)) {
        ws_fail_svc(this, svc, now, ERR_TIMEOUT);
        return 0;
    }

    /* poll transport state */
    let h = ru32(this.add(HA_HANDLE));
    let mut info = [0u8; 32];
    let fi: FWsInfo = core::mem::transmute(wsfn(svc, WS_SVC_INFO));
    if fi(svc, h, info.as_mut_ptr()) != 0 {
        ws_fail_svc(this, svc, now, ERR_IO);
        return 0;
    }
    let st = ri32(info.as_ptr());
    if st == 3 {
        /* transport error */
        ws_fail_svc(this, svc, now, ERR_CONNECT);
        return 0;
    }
    if st == 2 {
        /* closed underneath us */
        ws_fail_svc(this, svc, now, ERR_IO);
        return 0;
    }

    /* helper: drain one inbound message into scratch; returns the
       service rc and writes the true message length to lenout */
    let recv_one = |this: *mut u8, buf: *mut u8, cap: usize, lenout: &mut u32| -> i32 {
        let mut op: u32 = 0;
        let fr: FWsRecv = core::mem::transmute(wsfn(svc, WS_SVC_RECV));
        fr(svc, ru32(this.add(HA_HANDLE)), &mut op, buf, cap as u32, lenout)
    };

    match wsst {
        WS_CONNECT => {
            if st == 1 {
                /* upgrade complete — send auth */
                let mut cmd = [0u8; 320];
                let head = b"{\"type\":\"auth\",\"access_token\":\"";
                let mut cl = 0usize;
                core::ptr::copy_nonoverlapping(head.as_ptr(), cmd.as_mut_ptr(), head.len());
                cl += head.len();
                let tn = slen(this, HA_TOKEN, 255);
                if tn > 0 {
                    core::ptr::copy_nonoverlapping(
                        this.add(HA_TOKEN + 1),
                        cmd.as_mut_ptr().add(cl),
                        tn,
                    );
                    cl += tn;
                }
                cmd[cl] = b'"';
                cmd[cl + 1] = b'}';
                cl += 2;
                let fs: FWsSend = core::mem::transmute(wsfn(svc, WS_SVC_SEND));
                if fs(svc, h, 1, cmd.as_ptr(), cl as u32) != 0 {
                    ws_fail_svc(this, svc, now, ERR_IO);
                    return 0;
                }
                wi32(this.add(HA_WSSTATE), WS_AUTH_RECV);
            }
        }
        WS_AUTH_RECV | WS_SUB_RECV => {
            let mut msg = [0u8; 2048];
            loop {
                let mut mlen: u32 = 0;
                let rc = recv_one(this, msg.as_mut_ptr(), msg.len(), &mut mlen);
                if rc != 0 {
                    break;
                }
                let scanlen = (mlen as usize).min(msg.len());
                let mut tbuf = [0u8; 16];
                let tn = json_field(msg.as_ptr(), scanlen, b"type", tbuf.as_mut_ptr(), 15);
                if wsst == WS_AUTH_RECV {
                    /* HA pushes {"type":"auth_required"} as a greeting
                       before the verdict — skip anything that is not
                       the auth reply itself */
                    let okk = tn == 7 && matches_ci(&tbuf[..7], b"auth_ok");
                    let bad = tn == 12 && matches_ci(&tbuf[..12], b"auth_invalid");
                    if bad {
                        ws_fail_svc(this, svc, now, ERR_HTTP);
                        return 0;
                    }
                    if !okk {
                        break;
                    }
                    let body = b"{\"id\":1,\"type\":\"subscribe_events\",\"event_type\":\"state_changed\"}";
                    let fs: FWsSend = core::mem::transmute(wsfn(svc, WS_SVC_SEND));
                    if fs(svc, h, 1, body.as_ptr(), body.len() as u32) != 0 {
                        ws_fail_svc(this, svc, now, ERR_IO);
                        return 0;
                    }
                    wi32(this.add(HA_WSSTATE), WS_SUB_RECV);
                    wi32(this.add(HA_WSID), 1);
                } else {
                    /* subscribe result — accept any result frame */
                    wi32(this.add(HA_WSSTATE), WS_STREAM);
                    wi32(this.add(HA_HTTPCODE), 101);
                    wi(this.add(HA_DEADLINE), now);
                }
                /* one message per scan-phase is plenty — events are
                   drained in WS_STREAM */
                break;
            }
        }
        WS_STREAM => {
            /* liveness: reconnect after 180 s of silence */
            let mut got = false;
            let mut budget = 0;
            while budget < 4 {
                let mut msg = [0u8; 2048];
                let mut mlen: u32 = 0;
                let rc = recv_one(this, msg.as_mut_ptr(), msg.len(), &mut mlen);
                if rc != 0 {
                    break;
                }
                got = true;
                /* lenout truncation is accepted: state_changed events
                   for PLC entities are small */
                ws_event(this, msg.as_ptr(), (mlen as usize).min(msg.len()));
                budget += 1;
            }
            if got {
                wi(this.add(HA_DEADLINE), now);
            }
            if now.saturating_sub(ri(this.add(HA_DEADLINE))) > 180_000_000_000 {
                ws_fail_svc(this, svc, now, ERR_TIMEOUT);
                return 0;
            }
        }
        _ => {
            wi32(this.add(HA_WSSTATE), WS_IDLE);
        }
    }
    0
}

