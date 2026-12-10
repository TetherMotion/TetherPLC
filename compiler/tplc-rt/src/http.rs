//! tplc-rt builtin FB: generic HTTP(S) client (tplc-http service).
//!
//! FB_HttpRequest marshals one HTTP transaction per EXEC rising
//! edge into the tplc-http service vtable; the service shim forwards
//! to the out-of-sandbox tplc-netd helper (libcurl). Member offsets
//! are pinned by `tplc_mir::layout::builtin_http` — keep lockstep.
use crate::*;

// ---------------------------------------------------------------------------
// FB_HttpRequest member offsets (see builtin_fb_layout("FB_HttpRequest"))
// ---------------------------------------------------------------------------
pub(crate) const HTTP_METHOD_LEN: usize = 0;
pub(crate) const HTTP_METHOD: usize = 1;
pub(crate) const HTTP_URL_LEN: usize = 16;
pub(crate) const HTTP_URL: usize = 18;
pub(crate) const HTTP_HDRS_LEN: usize = 528;
pub(crate) const HTTP_HDRS: usize = 530;
pub(crate) const HTTP_BODY_LEN: usize = 1040;
pub(crate) const HTTP_BODY: usize = 1042;
pub(crate) const HTTP_TIMEOUT: usize = 1552;
pub(crate) const HTTP_TLS_FLAGS: usize = 1560;
pub(crate) const HTTP_EXEC: usize = 1564;
pub(crate) const HTTP_BUSY: usize = 1565;
pub(crate) const HTTP_DONE: usize = 1566;
pub(crate) const HTTP_LAST_EXEC: usize = 791;
pub(crate) const HTTP_FEED_DONE: usize = 792;
pub(crate) const HTTP_HANDLE: usize = 1572;
pub(crate) const HTTP_STATUS: usize = 1576;
pub(crate) const HTTP_CODE: usize = 804;
pub(crate) const HTTP_ERRID: usize = 1584;
pub(crate) const HTTP_RESP_HDRS_LEN: usize = 1588;
pub(crate) const HTTP_RESP_HDRS: usize = 1590;
pub(crate) const HTTP_RESP_BODY_LEN: usize = 2100;
pub(crate) const HTTP_RESP_BODY: usize = 2102;
pub(crate) const HTTP_TRUNCATED: usize = 2612;

// TplcHttpService vtable offsets (struct_size@0, abi@4, host@8)
pub(crate) const HTTP_SVC_BEGIN: usize = 16;
pub(crate) const HTTP_SVC_POLL: usize = 24;
pub(crate) const HTTP_SVC_FEED: usize = 32;
pub(crate) const HTTP_SVC_FEED_FINISH: usize = 40;

pub(crate) unsafe fn http_service(ctx: *const u8) -> *const u8 {
    let svcs = (ctx.add(CTX_SVC) as *const *const u8).read();
    if svcs.is_null() {
        return core::ptr::null();
    }
    let host = (svcs.add(SVC_HOST) as *const *mut u8).read();
    let gs = core::mem::transmute::<usize, unsafe extern "C" fn(*mut u8, *const u8, u32) -> *mut u8>(
        (svcs.add(SVC_GET_SERVICE) as *const usize).read(),
    );
    gs(host, c"tplc-http".as_ptr() as *const u8, 9) as *const u8
}

#[inline]
pub(crate) unsafe fn httpfn(svc: *const u8, off: usize) -> usize {
    (svc.add(off) as *const usize).read()
}

pub(crate) type FHttpBegin = unsafe extern "C" fn(*const u8, *const u8, *mut u32) -> i32;
pub(crate) type FHttpPoll = unsafe extern "C" fn(
    *const u8,
    u32,
    *mut u8,
    *mut u8,
    u32,
    *mut u8,
    u32,
) -> i32;
pub(crate) type FHttpFeed = unsafe extern "C" fn(*const u8, u32, *const u8, u32) -> i32;
pub(crate) type FHttpFeedFinish = unsafe extern "C" fn(*const u8, u32) -> i32;

#[inline]
pub(crate) unsafe fn http_fail(this: *mut u8, errid: u32) {
    wb(this.add(HTTP_BUSY), false);
    wb(this.add(HTTP_DONE), true);
    wu32(this.add(HTTP_HANDLE), 0);
    wu32(this.add(HTTP_ERRID), errid);
    wi32(this.add(HTTP_STATUS), 4);
}

/// `__tplc_rt_FB_HttpRequest` — EXEC rising edge starts one HTTP
/// transaction. BUSY stays set while http_poll drives it; the rt
/// feeds BODY once at start and accumulates the response stream
/// into RESP_HDRS/RESP_BODY (TRUNCATED when the body outgrows the
/// string). Terminal STATUS: 1 ok / 2 fail(http 4xx/5xx) /
/// 3 timeout / 4 error.
/// # Safety
/// `this` must point at a valid instance block of the documented
/// layout; `ctx` at a live `TplcCtx`.
#[no_mangle]
pub unsafe extern "C" fn __tplc_rt_FB_HttpRequest(this: *mut u8, ctx: *mut u8) -> i32 {
    let exec = rb(this.add(HTTP_EXEC));
    let last = rb(this.add(HTTP_LAST_EXEC));
    wb(this.add(HTTP_LAST_EXEC), exec);

    if !rb(this.add(HTTP_BUSY)) {
        if !(exec && !last) {
            return 0;
        }
        let svc = http_service(ctx);
        if svc.is_null() {
            http_fail(this, 99);
            return 0;
        }
        /* TplcHttpReq ABI v1 (1336 bytes): method[8] @0,
        url[256] @8, headers[1024] @264, body_mode u32 @1288,
        timeout_ms u32 @1292, tls_flags u32 @1296 */
        let mut req = [0u8; 1336];
        ftp_str_to_buf(this, HTTP_METHOD_LEN, HTTP_METHOD, 7, req.as_mut_ptr(), 8);
        ftp_str_to_buf(this, HTTP_URL_LEN, HTTP_URL, 255, req.as_mut_ptr().add(8), 256);
        ftp_str_to_buf(
            this,
            HTTP_HDRS_LEN,
            HTTP_HDRS,
            255,
            req.as_mut_ptr().add(264),
            1024,
        );
        /* body streams when the program provides one */
        let blen = (*this.add(HTTP_BODY_LEN) as usize).min(255);
        core::ptr::copy_nonoverlapping(
            if blen > 0 { 1u32 } else { 0u32 }.to_le_bytes().as_ptr(),
            req.as_mut_ptr().add(1288),
            4,
        );
        core::ptr::copy_nonoverlapping(
            ftp_timeout_ms(ri(this.add(HTTP_TIMEOUT)))
                .to_le_bytes()
                .as_ptr(),
            req.as_mut_ptr().add(1292),
            4,
        );
        core::ptr::copy_nonoverlapping(
            ru32(this.add(HTTP_TLS_FLAGS)).to_le_bytes().as_ptr(),
            req.as_mut_ptr().add(1296),
            4,
        );
        let mut h: u32 = 0;
        let f: FHttpBegin = core::mem::transmute(httpfn(svc, HTTP_SVC_BEGIN));
        let rc = f(svc, req.as_ptr(), &mut h);
        if rc != 0 {
            http_fail(this, (-rc) as u32);
            return 0;
        }
        wu32(this.add(HTTP_HANDLE), h);
        wb(this.add(HTTP_DONE), false);
        wb(this.add(HTTP_FEED_DONE), false);
        wb(this.add(HTTP_TRUNCATED), false);
        wu32(this.add(HTTP_ERRID), 0);
        wu32(this.add(HTTP_CODE), 0);
        wi32(this.add(HTTP_STATUS), 0);
        *this.add(HTTP_RESP_HDRS_LEN) = 0u8;
        *this.add(HTTP_RESP_BODY_LEN) = 0u8;
        wb(this.add(HTTP_BUSY), true);
    }

    if !rb(this.add(HTTP_BUSY)) {
        return 0;
    }
    let svc = http_service(ctx);
    if svc.is_null() {
        http_fail(this, 99);
        return 0;
    }

    /* feed the request body once (small STRING bodies fit the
       service feed window in one shot) */
    if !rb(this.add(HTTP_FEED_DONE)) {
        let blen = (*this.add(HTTP_BODY_LEN) as usize).min(255);
        if blen > 0 {
            let ff: FHttpFeed = core::mem::transmute(httpfn(svc, HTTP_SVC_FEED));
            ff(
                svc,
                ru32(this.add(HTTP_HANDLE)),
                this.add(HTTP_BODY).add(1),
                blen as u32,
            );
        }
        let ff: FHttpFeedFinish =
            core::mem::transmute(httpfn(svc, HTTP_SVC_FEED_FINISH));
        ff(svc, ru32(this.add(HTTP_HANDLE)));
        wb(this.add(HTTP_FEED_DONE), true);
    }

    /* TplcHttpInfo (64 bytes): status i32 @0, err i32 @4,
    http_code u32 @8, hdr_len u32 @12, total u64 @16, chunk u32 @24 */
    let mut info = [0u8; 64];
    let mut hdrbuf = [0u8; 1024];
    let mut chunkbuf = [0u8; 1024];
    let fp: FHttpPoll = core::mem::transmute(httpfn(svc, HTTP_SVC_POLL));
    let rc = fp(
        svc,
        ru32(this.add(HTTP_HANDLE)),
        info.as_mut_ptr(),
        hdrbuf.as_mut_ptr(),
        1024,
        chunkbuf.as_mut_ptr(),
        1024,
    );
    if rc != 0 {
        http_fail(this, (-rc) as u32);
        return 0;
    }

    /* response headers: copy once when they arrive (cap 255) */
    let hlen = ru32(info.as_ptr().add(12)) as usize;
    if hlen > 0 && *this.add(HTTP_RESP_HDRS_LEN) == 0 {
        let mut real = hlen;
        while real > 0 && *hdrbuf.as_ptr().add(real - 1) == 0 {
            real -= 1;
        }
        let take = real.min(255);
        core::ptr::copy_nonoverlapping(hdrbuf.as_ptr(), this.add(HTTP_RESP_HDRS), take);
        *this.add(HTTP_RESP_HDRS_LEN) = take as u8;
    }

    /* response body: append the chunk to RESP_BODY (cap 2047) */
    let chunk = ru32(info.as_ptr().add(24)) as usize;
    if chunk > 0 {
        let cur = *this.add(HTTP_RESP_BODY_LEN) as usize;
        let cap = 255usize;
        if cur < cap {
            let take = chunk.min(cap - cur);
            core::ptr::copy_nonoverlapping(
                chunkbuf.as_ptr(),
                this.add(HTTP_RESP_BODY).add(cur),
                take,
            );
            *this.add(HTTP_RESP_BODY_LEN) = (cur + take) as u8;
            if take < chunk {
                wb(this.add(HTTP_TRUNCATED), true);
            }
        } else {
            wb(this.add(HTTP_TRUNCATED), true);
        }
    }

    wi32(this.add(HTTP_STATUS), ri32(info.as_ptr()));
    wu32(this.add(HTTP_ERRID), ri32(info.as_ptr().add(4)) as u32);
    wu32(this.add(HTTP_CODE), ru32(info.as_ptr().add(8)));
    let st = ri32(info.as_ptr());
    if (1..=4).contains(&st) {
        wb(this.add(HTTP_BUSY), false);
        wb(this.add(HTTP_DONE), true);
        wu32(this.add(HTTP_HANDLE), 0);
    }
    0
}
