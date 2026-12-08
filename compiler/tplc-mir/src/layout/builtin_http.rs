//! builtin layouts: generic HTTP(S) client (tplc-http service).
use super::*;

pub(super) fn arm_fb_http_request(off: u64, m: &mut Members) -> u64 {
    let mut push = |o: &mut u64, n: &str, t: Type| {
        let a = t.align();
        *o = (*o + a - 1) & !(a - 1);
        m.insert(n.to_string(), (*o, t.clone()));
        *o += t.size();
    };
    let mut off = off;
    /* FB_HttpRequest — tplc-http service bridge (generic HTTP(S)
       client executed by the out-of-sandbox tplc-netd helper over
       libcurl). EXEC rising edge starts one request; the rt feeds
       BODY once and accumulates the streamed response into
       RESP_HDRS/RESP_BODY (TRUNCATED when the body exceeds
       the string cap — ST strings cap at 255). STATUS mirrors the service: 0 pending,
       1 ok, 2 fail (http 4xx/5xx), 3 timeout, 4 error, 5 more. */
    let udint = || Type::Int {
        signed: false,
        bits: 32,
    };
    let dint = || Type::Int {
        signed: true,
        bits: 32,
    };
    push(&mut off, "VERB", Type::Str { cap: 7 });
    push(&mut off, "URL", Type::Str { cap: 255 });
    push(&mut off, "HDRS", Type::Str { cap: 255 });
    push(&mut off, "BODY", Type::Str { cap: 255 });
    push(&mut off, "TIMEOUT", Type::Time);
    push(&mut off, "TLS_FLAGS", udint());
    push(&mut off, "EXEC", Type::Bool);
    push(&mut off, "BUSY", Type::Bool);
    push(&mut off, "DONE", Type::Bool);
    push(&mut off, "__last_exec", Type::Bool);
    push(&mut off, "__feed_done", Type::Bool);
    push(&mut off, "HANDLE", udint());
    push(&mut off, "STATUS", dint());
    push(&mut off, "HTTP_CODE", udint());
    push(&mut off, "ERRID", udint());
    push(&mut off, "RESP_HDRS", Type::Str { cap: 255 });
    push(&mut off, "RESP_BODY", Type::Str { cap: 255 });
    push(&mut off, "TRUNCATED", Type::Bool);
    off
}
