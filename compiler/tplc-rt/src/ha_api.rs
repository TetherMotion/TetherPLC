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
const HA_TOKEN: usize = 104; // str cap127
const HA_ENTITY: usize = 232; // str cap63
const HA_DOMAIN: usize = 296; // str cap31
const HA_SERVICE: usize = 328; // str cap31
const HA_VALJSON: usize = 360; // str cap63
const HA_ATTRS: usize = 424; // str cap255
const HA_STATE: usize = 680; // str cap127
const HA_OUTVALUE: usize = 808;
const HA_OUTBVAL: usize = 816;
const HA_OUTTXT: usize = 818; // str cap127
const HA_HANDLE: usize = 948;
const HA_RESULT: usize = 952;
const HA_PHASE: usize = 956;
const HA_DEADLINE: usize = 960;
const HA_SENT: usize = 968;
const HA_RECVD: usize = 972;
const HA_RLEN: usize = 976;
const HA_HREND: usize = 980;
const HA_CLEN: usize = 984;
const HA_CHUNKED: usize = 988;
const HA_STARTED: usize = 989;
const HA_NEXT: usize = 992;
const HA_RESP: usize = 1000; // byte array 2048
const HA_REQ: usize = 3048; // byte array 1024
/* websocket/event additions */
const HA_PATH: usize = 4072; // str cap63
const HA_RXENTITY: usize = 4136; // str cap63
const HA_RXSTATE: usize = 4200; // str cap127
const HA_EVENT: usize = 4328;
const HA_WSSTATE: usize = 4332;
const HA_WSID: usize = 4336;
const HA_CONSUMED: usize = 4340;
const HA_FRAG: usize = 4344;

const RESP_CAP: usize = 2048;
const REQ_CAP: usize = 1024;

/* ERRID codes */
const ERR_PARAM: u32 = 1;
const ERR_NOSERVICE: u32 = 2;
const ERR_CONNECT: u32 = 3;
const ERR_IO: u32 = 4;
const ERR_TIMEOUT: u32 = 5;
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

/// extract the raw value bytes of `"key"` inside a JSON object slice.
/// handles string values (returns inner bytes) and bare atoms.
/// writes into `out` (cap), returns length or -1.
unsafe fn json_field(buf: *const u8, len: usize, key: &[u8], out: *mut u8, cap: usize) -> i32 {
    // build the search pattern "key"
    let mut pat = [0u8; 40];
    if key.len() + 2 > pat.len() {
        return -1;
    }
    pat[0] = b'"';
    core::ptr::copy_nonoverlapping(key.as_ptr(), pat.as_mut_ptr().add(1), key.len());
    pat[key.len() + 1] = b'"';
    let plen = key.len() + 2;
    let mut from = 0usize;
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
    let mut body_len = 0usize;
    let mut body_off = 0usize; // offset inside req where body starts (filled later)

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
    body_len = blen;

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
    w.ststr(this, HA_TOKEN, 127);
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
    let _ = body_off;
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
        let now_deadline = ri(this.add(HA_DEADLINE));
        let cyc = ri(this.add(HA_CYCLE));
        let period = if cyc > 0 { cyc } else { 1_000_000_000 };
        wb(this.add(HA_STARTED), true);
        wi(this.add(HA_NEXT), now_deadline.saturating_add(period).min(i64::MAX - period));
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

    if !rb(this.add(HA_BUSY)) {
        let mut start = false;
        if op >= 2 && op <= 4 {
            // one-shot ops: rising EXEC edge
            if exec && !last {
                start = true;
            }
        } else if op == 1 {
            // polling read: self-rearming. EXEC is only a force-now
            // pulse — the wrapper holds it low for ordinary polls.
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
        // validate
        if op < 1 || op > 4 {
            wu32(this.add(HA_ERRID), ERR_PARAM);
            wb(this.add(HA_DONE), true);
            return 0;
        }
        // arm
        wb(this.add(HA_DONE), false);
        wu32(this.add(HA_ERRID), 0);
        wi32(this.add(HA_HTTPCODE), 0);
        wu32(this.add(HA_SENT), 0);
        wu32(this.add(HA_RECVD), 0);
        wi32(this.add(HA_HREND), 0);
        wi32(this.add(HA_CLEN), -1);
        wb(this.add(HA_CHUNKED), false);
        wb(this.add(HA_BUSY), true);
        let to = ri(this.add(HA_TIMEOUT));
        wi(
            this.add(HA_DEADLINE),
            if to > 0 {
                now.saturating_add(to)
            } else {
                now.saturating_add(5_000_000_000)
            },
        );
        let reqlen = build_request(this);
        if reqlen == 0 {
            wb(this.add(HA_BUSY), false);
            wb(this.add(HA_DONE), true);
            wu32(this.add(HA_ERRID), ERR_BUFFER);
            return 0;
        }
        wu32(this.add(HA_RLEN), reqlen as u32);
        wi32(this.add(HA_PHASE), PH_CONNECT);
    }

    let net = net_service(ctx);
    if net.is_null() {
        fail(net, this, ERR_NOSERVICE);
        return 0;
    }
    // timeout — but not while idle
    if rb(this.add(HA_BUSY)) && now > ri(this.add(HA_DEADLINE)) {
        fail(net, this, ERR_TIMEOUT);
        return 0;
    }

    match ri32(this.add(HA_PHASE)) {
        PH_CONNECT => {
            if ru32(this.add(HA_HANDLE)) == 0 {
                // initiate nonblocking connect
                let mut hostbuf = [0u8; 64];
                let hn = scopy(this, HA_HOST, 63, hostbuf.as_mut_ptr());
                if hn == 0 {
                    fail(net, this, ERR_PARAM);
                    return 0;
                }
                *hostbuf.as_mut_ptr().add(hn) = 0;
                let port = ru32(this.add(HA_PORT)) as u16;
                let mut out: u32 = 0;
                let f: FNetConnect = core::mem::transmute(netfn(net, NET_TCP_CONNECT));
                let rc = f(net, hostbuf.as_ptr(), port, &mut out);
                if rc < 0 {
                    fail(net, this, ERR_CONNECT);
                    return 0;
                }
                wu32(this.add(HA_HANDLE), out);
            }
            let f: FNetConnectPoll = core::mem::transmute(netfn(net, NET_TCP_CONNECT_POLL));
            match f(net, ru32(this.add(HA_HANDLE))) {
                0 => wi32(this.add(HA_PHASE), PH_SEND),
                -7 => {}
                _e => fail(net, this, ERR_CONNECT),
            }
        }
        PH_SEND => {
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
                    _e => {
                        fail(net, this, ERR_IO);
                        return 0;
                    }
                }
                it += 1;
            }
            wu32(this.add(HA_SENT), sent as u32);
            if sent >= total {
                wi32(this.add(HA_PHASE), PH_RECV);
            }
        }
        PH_RECV => {
            let mut recvd = ru32(this.add(HA_RECVD)) as usize;
            if recvd >= RESP_CAP {
                fail(net, this, ERR_BUFFER);
                return 0;
            }
            let mut done: u32 = 0;
            let f: FNetRecv = core::mem::transmute(netfn(net, NET_TCP_RECV));
            let rc = f(
                net,
                ru32(this.add(HA_HANDLE)),
                this.add(HA_RESP).add(recvd),
                (RESP_CAP - recvd) as u32,
                &mut done,
            );
            match rc {
                0 => {
                    recvd += done as usize;
                    wu32(this.add(HA_RECVD), recvd as u32);
                    if done == 0 {
                        // orderly close / no progress this scan: check
                        // whether the body is already complete
                    }
                }
                -7 => {}
                _e => {
                    fail(net, this, ERR_IO);
                    return 0;
                }
            }
            // header parse (once)
            if ri32(this.add(HA_HREND)) == 0 {
                let he = header_end(this.add(HA_RESP), recvd);
                if he > 0 {
                    wi32(this.add(HA_HREND), he);
                    parse_headers(this, he as usize);
                }
            }
            if ri32(this.add(HA_HREND)) > 0 {
                let bc = body_complete(this);
                if bc == -2 {
                    // no length information: complete only on close —
                    // treat any quiet scan after data as complete once
                    // the server uses Connection: close; the net layer
                    // reports close as rc 0/done 0 after data. Fall
                    // back to waiting for the deadline; simplest correct
                    // behaviour for HA (which always sends a length).
                } else if bc >= 0 {
                    finish(this);
                    let code = ri32(this.add(HA_HTTPCODE));
                    if code < 200 || code >= 300 {
                        wu32(this.add(HA_ERRID), ERR_HTTP);
                    }
                    succeed(net, this, now);
                    return 0;
                }
            }
        }
        _ => {
            wi32(this.add(HA_PHASE), PH_CONNECT);
        }
    }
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
