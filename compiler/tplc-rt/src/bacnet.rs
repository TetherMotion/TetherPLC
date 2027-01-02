//! tplc-rt builtin FB: bacnet.
use crate::*;

/* ---------------- FB_Bacnet (tplc-bacnet bridge) ---------------- */

// member offsets — keep in lockstep with builtin_fb_layout
// "FB_Bacnet"
pub(crate) const BAC_HOST_LEN: usize = 0;
pub(crate) const BAC_HOST: usize = 2;
pub(crate) const BAC_PORT: usize = 32;
pub(crate) const BAC_FUNC: usize = 36;
pub(crate) const BAC_OBJ_TYPE: usize = 40;
pub(crate) const BAC_OBJ_INST: usize = 44;
pub(crate) const BAC_PROP_ID: usize = 48;
pub(crate) const BAC_HAS_IDX: usize = 52;
pub(crate) const BAC_HAS_PRIO: usize = 53;
pub(crate) const BAC_HAS_RANGE: usize = 54;
pub(crate) const BAC_PROP_IDX: usize = 56;
pub(crate) const BAC_PRIORITY: usize = 60;
pub(crate) const BAC_RANGE_LO: usize = 64;
pub(crate) const BAC_RANGE_HI: usize = 68;
pub(crate) const BAC_VAL_TYPE: usize = 72;
pub(crate) const BAC_VLEN: usize = 76;
pub(crate) const BAC_TIMEOUT: usize = 80;
pub(crate) const BAC_VAL: usize = 88;
pub(crate) const BAC_HANDLE: usize = 344;
pub(crate) const BAC_STATUS: usize = 348;
pub(crate) const BAC_R_SERVICE: usize = 352;
pub(crate) const BAC_R_APDU: usize = 356;
pub(crate) const BAC_R_OBJ_TYPE: usize = 360;
pub(crate) const BAC_R_OBJ_INST: usize = 364;
pub(crate) const BAC_R_PROP_ID: usize = 368;
pub(crate) const BAC_R_VTYPE: usize = 372;
pub(crate) const BAC_R_VLEN: usize = 376;
pub(crate) const BAC_R_VAL: usize = 380;
pub(crate) const BAC_DEV_COUNT: usize = 636;
pub(crate) const BAC_DEV_ID: usize = 640;
pub(crate) const BAC_DEV_IP: usize = 672;
pub(crate) const BAC_DEV_VENDOR: usize = 704;
pub(crate) const BAC_DEV_MAX_APDU: usize = 708;
pub(crate) const BAC_DEV_SEG: usize = 712;
pub(crate) const BAC_ERRID: usize = 716;
pub(crate) const BAC_EXEC: usize = 720;
pub(crate) const BAC_BUSY: usize = 721;
pub(crate) const BAC_DONE: usize = 722;
pub(crate) const BAC_LAST_EXEC: usize = 723;

pub(crate) const BAC_SVC_BEGIN: usize = 16;
pub(crate) const BAC_SVC_POLL: usize = 24;
pub(crate) const BAC_SVC_ABORT: usize = 32;
pub(crate) const BAC_SVC_LISTEN: usize = 40;
pub(crate) const BAC_SVC_UNLISTEN: usize = 48;
pub(crate) const BAC_SVC_COV_SUB: usize = 56;
pub(crate) const BAC_SVC_COV_SUB_POLL: usize = 64;
pub(crate) const BAC_SVC_COV_POLL: usize = 72;
pub(crate) const BAC_SVC_WHO_HAS: usize = 80;

/* ABI v2 listener members */
pub(crate) const BAC_LPORT: usize = 724;
pub(crate) const BAC_LHANDLE: usize = 728;
pub(crate) const BAC_LISTENING: usize = 732;
pub(crate) const BAC_LISTEN: usize = 733;
pub(crate) const BAC_UNLISTEN: usize = 734;
pub(crate) const BAC_LAST_LISTEN: usize = 735;
pub(crate) const BAC_LAST_UNLISTEN: usize = 736;
pub(crate) const BAC_COV_LIFE: usize = 740;
pub(crate) const BAC_COV_CONF: usize = 744;
pub(crate) const BAC_SUB_HANDLE: usize = 748;
pub(crate) const BAC_SUB_BUSY: usize = 752;
pub(crate) const BAC_SUB_DONE: usize = 753;
pub(crate) const BAC_SUB_STATUS: usize = 756;
pub(crate) const BAC_COV_SUB: usize = 760;
pub(crate) const BAC_LAST_COVSUB: usize = 761;
pub(crate) const BAC_WHOHAS: usize = 762;
pub(crate) const BAC_LAST_WHOHAS: usize = 763;
pub(crate) const BAC_COVPOLL: usize = 764;
pub(crate) const BAC_LAST_COVPOLL: usize = 765;
pub(crate) const BAC_MSG_KIND: usize = 768;
pub(crate) const BAC_MSG_PROC: usize = 772;
pub(crate) const BAC_MSG_INIT: usize = 776;
pub(crate) const BAC_MSG_MON: usize = 780;
pub(crate) const BAC_MSG_TREM: usize = 784;
pub(crate) const BAC_MSG_PEER: usize = 788;
pub(crate) const BAC_MSG_NVALS: usize = 792;
pub(crate) const BAC_MSG_NAME_LEN: usize = 796;
pub(crate) const BAC_MSG_NAME: usize = 798;
pub(crate) const BAC_MSG_VPROP: usize = 924;
pub(crate) const BAC_MSG_VIDX: usize = 956;
pub(crate) const BAC_MSG_VTYPE: usize = 988;
pub(crate) const BAC_MSG_VLEN: usize = 1020;
pub(crate) const BAC_MSG_VVAL: usize = 1052;
pub(crate) const BAC_WHONAME_LEN: usize = 1564;
pub(crate) const BAC_WHONAME: usize = 1566;

/* ABI v3 ReadPropertyMultiple members */
pub(crate) const BAC_RPM_N: usize = 1692;
pub(crate) const BAC_RPM_OBJ_TYPE: usize = 1696;
pub(crate) const BAC_RPM_OBJ_INST: usize = 1712;
pub(crate) const BAC_RPM_PROP_ID: usize = 1728;
pub(crate) const BAC_RPM_HAS_IDX: usize = 1744;
pub(crate) const BAC_RPM_PROP_IDX: usize = 1760;
pub(crate) const BAC_RPM_HANDLE: usize = 1776;
pub(crate) const BAC_RPM_STATUS: usize = 1780;
pub(crate) const BAC_RPM_ERRID: usize = 1784;
pub(crate) const BAC_RPM_NRES: usize = 1788;
pub(crate) const BAC_RPM_R_OTYPE: usize = 1792;
pub(crate) const BAC_RPM_R_OINST: usize = 1824;
pub(crate) const BAC_RPM_R_PROP: usize = 1856;
pub(crate) const BAC_RPM_R_IDX: usize = 1888;
pub(crate) const BAC_RPM_R_ERR: usize = 1920;
pub(crate) const BAC_RPM_R_ERRC: usize = 1952;
pub(crate) const BAC_RPM_R_VTYPE: usize = 1984;
pub(crate) const BAC_RPM_R_VLEN: usize = 2016;
pub(crate) const BAC_RPM_R_VAL: usize = 2048;
pub(crate) const BAC_RPM_EXEC: usize = 2560;
pub(crate) const BAC_RPM_BUSY: usize = 2561;
pub(crate) const BAC_RPM_DONE: usize = 2562;
pub(crate) const BAC_RPM_LAST_EXEC: usize = 2563;

pub(crate) const BAC_SVC_RPM_BEGIN: usize = 88;
pub(crate) const BAC_SVC_RPM_POLL: usize = 96;
pub(crate) const BAC_SVC_EVT_BEGIN: usize = 104;
pub(crate) const BAC_SVC_EVT_POLL: usize = 112;
pub(crate) const BAC_SVC_EVENT_POLL: usize = 120;
pub(crate) const BAC_SVC_FD_REG: usize = 128;
pub(crate) const BAC_SVC_FD_POLL: usize = 136;
pub(crate) const BAC_SVC_BBMD_ENABLE: usize = 144;
pub(crate) const BAC_SVC_BBMD_POLL: usize = 152;

/* ABI v4 event/alarm query members */
pub(crate) const BAC_EVT_SVC: usize = 2564;
pub(crate) const BAC_EVT_PROC: usize = 2568;
pub(crate) const BAC_EVT_OBJ_TYPE: usize = 2572;
pub(crate) const BAC_EVT_OBJ_INST: usize = 2576;
pub(crate) const BAC_EVT_STATE: usize = 2580;
pub(crate) const BAC_EVT_TOD: usize = 2584;
pub(crate) const BAC_EVT_SRC: usize = 2588; /* len u16 @2588, chars @2590 */
pub(crate) const BAC_EVT_HAS_CURSOR: usize = 2652;
pub(crate) const BAC_EVT_CUR_TYPE: usize = 2656;
pub(crate) const BAC_EVT_CUR_INST: usize = 2660;
pub(crate) const BAC_EVT_HANDLE: usize = 2664;
pub(crate) const BAC_EVT_STATUS: usize = 2668;
pub(crate) const BAC_EVT_ERRID: usize = 2672;
pub(crate) const BAC_EVT_NSUM: usize = 2676;
pub(crate) const BAC_EVT_MORE: usize = 2680;
pub(crate) const BAC_EVT_S_OTYPE: usize = 2684;
pub(crate) const BAC_EVT_S_OINST: usize = 2700;
pub(crate) const BAC_EVT_S_STATE: usize = 2716;
pub(crate) const BAC_EVT_S_ACKED: usize = 2732;
pub(crate) const BAC_EVT_S_NTYPE: usize = 2748;
pub(crate) const BAC_EVT_S_NENABLE: usize = 2764;
pub(crate) const BAC_EVT_S_NTSTAMP: usize = 2780;
pub(crate) const BAC_EVT_S_TSTAMP: usize = 2796;
pub(crate) const BAC_EVT_S_NPRIO: usize = 2812;
pub(crate) const BAC_EVT_S_PRIO: usize = 2828;
pub(crate) const BAC_EVT_EXEC: usize = 2844;
pub(crate) const BAC_EVT_BUSY: usize = 2845;
pub(crate) const BAC_EVT_DONE: usize = 2846;
pub(crate) const BAC_EVT_LAST_EXEC: usize = 2847;

/* ABI v5 EventNotification members */
pub(crate) const BAC_ENF_POLL: usize = 2848;
pub(crate) const BAC_ENF_LAST_POLL: usize = 2849;
pub(crate) const BAC_ENF_KIND: usize = 2852;
pub(crate) const BAC_ENF_PROC: usize = 2856;
pub(crate) const BAC_ENF_INIT: usize = 2860;
pub(crate) const BAC_ENF_EOBJ: usize = 2864;
pub(crate) const BAC_ENF_TSTAMP: usize = 2868;
pub(crate) const BAC_ENF_TSKIND: usize = 2872;
pub(crate) const BAC_ENF_NCLASS: usize = 2876;
pub(crate) const BAC_ENF_PRIO: usize = 2880;
pub(crate) const BAC_ENF_ETYPE: usize = 2884;
pub(crate) const BAC_ENF_NTYPE: usize = 2888;
pub(crate) const BAC_ENF_FSTATE: usize = 2892;
pub(crate) const BAC_ENF_TOSTATE: usize = 2896;
pub(crate) const BAC_ENF_FLAGS: usize = 2900;
pub(crate) const BAC_ENF_MTEXT_LEN: usize = 2904;
pub(crate) const BAC_ENF_MTEXT: usize = 2906;
pub(crate) const BAC_ENF_VTAG: usize = 3032;
pub(crate) const BAC_ENF_VLEN: usize = 3036;
pub(crate) const BAC_ENF_VAL: usize = 3040;

/* ABI v6 Foreign-Device (BBMD) members */
pub(crate) const BAC_FD_REG: usize = 3168;
pub(crate) const BAC_FD_LAST_REG: usize = 3169;
pub(crate) const BAC_FD_TTL: usize = 3172;
pub(crate) const BAC_FD_HOST_LEN: usize = 3176;
pub(crate) const BAC_FD_HOST: usize = 3178;
pub(crate) const BAC_FD_PORT: usize = 3208;
pub(crate) const BAC_FD_POLL: usize = 3212;
pub(crate) const BAC_FD_STATE: usize = 3216;
pub(crate) const BAC_FD_BBIP: usize = 3220;
pub(crate) const BAC_FD_BPORT: usize = 3224;
pub(crate) const BAC_FD_RTTL: usize = 3228;
pub(crate) const BAC_FD_RENEW: usize = 3232;
pub(crate) const BAC_FD_LCODE: usize = 3236;

/* ABI v7 BBMD role members */
pub(crate) const BAC_BBMD_EN: usize = 3240;
pub(crate) const BAC_BBMD_LAST_EN: usize = 3241;
pub(crate) const BAC_BBMD_POLL: usize = 3242;
pub(crate) const BAC_BBMD_ENABLED: usize = 3244;
pub(crate) const BAC_BBMD_NFD: usize = 3248;
pub(crate) const BAC_BBMD_NBDT: usize = 3252;
pub(crate) const BAC_BBMD_NFWD: usize = 3256;
pub(crate) const BAC_BBMD_NREG: usize = 3260;
pub(crate) const BAC_BBMD_LCODE: usize = 3264;

/// service lookup for "tplc-bacnet" (11 chars)
pub(crate) unsafe fn bacnet_service(ctx: *const u8) -> *const u8 {
    let svcs = (ctx.add(CTX_SVC) as *const *const u8).read();
    if svcs.is_null() {
        return core::ptr::null();
    }
    let host = (svcs.add(SVC_HOST) as *const *mut u8).read();
    let gs = core::mem::transmute::<usize, unsafe extern "C" fn(*mut u8, *const u8, u32) -> *mut u8>(
        (svcs.add(SVC_GET_SERVICE) as *const usize).read(),
    );
    gs(host, c"tplc-bacnet".as_ptr() as *const u8, 11) as *const u8
}

/// load a TplcBacnetService slot as a raw pointer-sized value
#[inline]
pub(crate) unsafe fn bacfn(svc: *const u8, off: usize) -> usize {
    (svc.add(off) as *const usize).read()
}

pub(crate) type FBacBegin = unsafe extern "C" fn(*const u8, *const u8, *mut u32) -> i32;
pub(crate) type FBacPoll =
    unsafe extern "C" fn(*const u8, u32, *mut u8, *mut u8, u32, *mut u32, *mut u8, u32) -> i32;
#[inline]
pub(crate) unsafe fn bac_fail(this: *mut u8, errid: u32) {
    wb(this.add(BAC_BUSY), false);
    wb(this.add(BAC_DONE), true);
    wu32(this.add(BAC_HANDLE), 0);
    wu32(this.add(BAC_ERRID), errid);
    wi32(this.add(BAC_STATUS), -1);
}

/// `__tplc_rt_FB_Bacnet` — EXEC rising edge begins one BACnet/IP
/// transaction (FUNC + request fields); while BUSY the transaction
/// is polled each scan until STATUS leaves PENDING or the
/// service-side TIMEOUT. R_*/DEV_* outputs mirror the response.
/// # Safety
/// `this` must point at a valid instance block of the documented
/// layout; `ctx` at a live `TplcCtx`.
#[no_mangle]
pub unsafe extern "C" fn __tplc_rt_FB_Bacnet(this: *mut u8, ctx: *mut u8) -> i32 {
    /* ---- ABI v2 listener surface ---- */
    let svc = bacnet_service(ctx);
    if svc.is_null() {
        return 0;
    }

    /* LISTEN rising edge -> bac_listen(port, &lh) */
    let listen = rb(this.add(BAC_LISTEN));
    let last_listen = rb(this.add(BAC_LAST_LISTEN));
    wb(this.add(BAC_LAST_LISTEN), listen);
    if listen && !last_listen {
        let mut lh: u32 = 0;
        let f: unsafe extern "C" fn(*const u8, u16, *mut u32) -> i32 =
            core::mem::transmute(bacfn(svc, BAC_SVC_LISTEN));
        let rc = f(svc, ru32(this.add(BAC_LPORT)) as u16, &mut lh);
        if rc == 0 {
            wu32(this.add(BAC_LHANDLE), lh);
            wb(this.add(BAC_LISTENING), true);
            wu32(this.add(BAC_ERRID), 0);
        } else {
            wu32(this.add(BAC_LHANDLE), 0);
            wb(this.add(BAC_LISTENING), false);
            wu32(this.add(BAC_ERRID), (-rc) as u32);
        }
    }
    /* UNLISTEN rising edge -> bac_unlisten(lh) */
    let unl = rb(this.add(BAC_UNLISTEN));
    let last_unl = rb(this.add(BAC_LAST_UNLISTEN));
    wb(this.add(BAC_LAST_UNLISTEN), unl);
    if unl && !last_unl {
        let f: unsafe extern "C" fn(*const u8, u32) -> i32 =
            core::mem::transmute(bacfn(svc, BAC_SVC_UNLISTEN));
        let _ = f(svc, ru32(this.add(BAC_LHANDLE)));
        wb(this.add(BAC_SUB_BUSY), false);
        wb(this.add(BAC_SUB_DONE), false);
        wu32(this.add(BAC_SUB_HANDLE), 0);
        wb(this.add(BAC_LISTENING), false);
        wu32(this.add(BAC_LHANDLE), 0);
    }

    /* COV_SUB rising edge -> bac_cov_subscribe; SUB_BUSY polls the
       subscription ACK each scan until terminal */
    let covsub = rb(this.add(BAC_COV_SUB));
    let last_covsub = rb(this.add(BAC_LAST_COVSUB));
    wb(this.add(BAC_LAST_COVSUB), covsub);
    if covsub && !last_covsub && rb(this.add(BAC_LISTENING)) {
        /* same TplcBacnetReq layout as begin; func forced to 4 */
        let mut req = [0u8; 316];
        req[0..4].copy_from_slice(&4u32.to_le_bytes());
        let hn = crate::rslen(this, BAC_HOST_LEN).min(15);
        crate::sunits_to_bytes(this, BAC_HOST, req.as_mut_ptr().add(4), hn);
        let port = ru32(this.add(BAC_PORT)) as u16;
        req[20..22].copy_from_slice(&port.to_le_bytes());
        req[24..28]
            .copy_from_slice(&ru32(this.add(BAC_OBJ_TYPE)).to_le_bytes());
        req[28..32]
            .copy_from_slice(&ru32(this.add(BAC_OBJ_INST)).to_le_bytes());
        /* aux0 @48 = lifetime, aux1 @52 unused; flags @44 bit3 =
           issueConfirmedNotifications */
        req[48..52]
            .copy_from_slice(&ru32(this.add(BAC_COV_LIFE)).to_le_bytes());
        let mut flags: u32 = 0;
        if rb(this.add(BAC_COV_CONF)) {
            flags |= 8;
        }
        req[44..48].copy_from_slice(&flags.to_le_bytes());
        req[56..58]
            .copy_from_slice(&(ru32(this.add(BAC_VLEN)).min(256) as u16).to_le_bytes());
        let tns = ri(this.add(BAC_TIMEOUT));
        let tms = if tns > 0 {
            (tns / 1_000_000).min(60000) as u16
        } else {
            0
        };
        req[58..60].copy_from_slice(&tms.to_le_bytes());
        let mut sub: u32 = 0;
        let f: unsafe extern "C" fn(
            *const u8,
            u32,
            *const u8,
            u32,
            *mut u32,
        ) -> i32 = core::mem::transmute(bacfn(svc, BAC_SVC_COV_SUB));
        let rc = f(
            svc,
            ru32(this.add(BAC_LHANDLE)),
            req.as_ptr(),
            tms as u32,
            &mut sub,
        );
        if rc == 0 {
            wu32(this.add(BAC_SUB_HANDLE), sub);
            wb(this.add(BAC_SUB_BUSY), true);
            wb(this.add(BAC_SUB_DONE), false);
            wi32(this.add(BAC_SUB_STATUS), 0);
            wu32(this.add(BAC_ERRID), 0);
        } else {
            wu32(this.add(BAC_SUB_HANDLE), 0);
            wb(this.add(BAC_SUB_BUSY), false);
            wb(this.add(BAC_SUB_DONE), true);
            wi32(this.add(BAC_SUB_STATUS), -1);
            wu32(this.add(BAC_ERRID), (-rc) as u32);
        }
    }
    if rb(this.add(BAC_SUB_BUSY)) {
        let mut info = [0u8; 64];
        let f: unsafe extern "C" fn(*const u8, u32, u32, *mut u8) -> i32 =
            core::mem::transmute(bacfn(svc, BAC_SVC_COV_SUB_POLL));
        let rc = f(
            svc,
            ru32(this.add(BAC_LHANDLE)),
            ru32(this.add(BAC_SUB_HANDLE)),
            info.as_mut_ptr(),
        );
        if rc != 0 {
            wb(this.add(BAC_SUB_BUSY), false);
            wb(this.add(BAC_SUB_DONE), true);
            wu32(this.add(BAC_SUB_HANDLE), 0);
            wi32(this.add(BAC_SUB_STATUS), -1);
            wu32(this.add(BAC_ERRID), (-rc) as u32);
        } else {
            let st = ri32(info.as_ptr());
            wi32(this.add(BAC_SUB_STATUS), st);
            if st != 0 {
                wb(this.add(BAC_SUB_BUSY), false);
                wb(this.add(BAC_SUB_DONE), true);
                /* SUB_HANDLE keeps the finished subscription id so
                   callers can correlate DONE with the request */
            }
        }
    }

    /* WHOHAS rising edge -> bac_who_has; search name = VAL bytes */
    let wh = rb(this.add(BAC_WHOHAS));
    let last_wh = rb(this.add(BAC_LAST_WHOHAS));
    wb(this.add(BAC_LAST_WHOHAS), wh);
    if wh && !last_wh && rb(this.add(BAC_LISTENING)) {
        /* TplcBacnetPeer (20 bytes): host[16] @0, port u16le @16 */
        let hn = crate::rslen(this, BAC_HOST_LEN).min(15);
        let mut peer = [0u8; 20];
        crate::sunits_to_bytes(this, BAC_HOST, peer.as_mut_ptr(), hn);
        let port = ru32(this.add(BAC_PORT)) as u16;
        peer[16..18].copy_from_slice(&port.to_le_bytes());
        let vlen = crate::rslen(this, BAC_WHONAME_LEN).min(63) as u32;
        let mut name = [0u8; 64];
        crate::sunits_to_bytes(this, BAC_WHONAME, name.as_mut_ptr(), vlen as usize);
        let mut lo = ru32(this.add(BAC_RANGE_LO));
        let mut hi = ru32(this.add(BAC_RANGE_HI));
        if lo == 0 && hi == 0 {
            lo = 0xFFFF_FFFF;
            hi = 0xFFFF_FFFF;
        }
        let f: unsafe extern "C" fn(
            *const u8,
            u32,
            *const u8,
            *const u8,
            u32,
            u32,
            u32,
        ) -> i32 = core::mem::transmute(bacfn(svc, BAC_SVC_WHO_HAS));
        let rc = f(
            svc,
            ru32(this.add(BAC_LHANDLE)),
            peer.as_ptr(),
            name.as_ptr(),
            vlen,
            lo,
            hi,
        );
        if rc != 0 {
            wu32(this.add(BAC_ERRID), (-rc) as u32);
        }
    }

    /* COVPOLL held high drains one queued message per scan;
       MSG_* keep the last popped message on an empty queue */
    if rb(this.add(BAC_COVPOLL)) && rb(this.add(BAC_LISTENING)) {
        let mut msg = [0u8; 740];
        wu32(msg.as_mut_ptr(), 740);
        let f: unsafe extern "C" fn(*const u8, u32, *mut u8) -> i32 =
            core::mem::transmute(bacfn(svc, BAC_SVC_COV_POLL));
        let rc = f(svc, ru32(this.add(BAC_LHANDLE)), msg.as_mut_ptr());
        if rc == 0 {
            /* TplcBacnetCovMsg (740 bytes): size @0, kind @4,
               process_id @8, initiator @12, monitored @16,
               time_remaining @20, peer_ip @24, nvals @28,
               name_len @32, name[64] @36, vals @100 (8 x 80:
               prop_id@0 prop_idx@4 val_type@8 val_len@12 val@16) */
            wu32(this.add(BAC_MSG_KIND), ru32(msg.as_ptr().add(4)));
            wu32(this.add(BAC_MSG_PROC), ru32(msg.as_ptr().add(8)));
            wu32(this.add(BAC_MSG_INIT), ru32(msg.as_ptr().add(12)));
            wu32(this.add(BAC_MSG_MON), ru32(msg.as_ptr().add(16)));
            wu32(this.add(BAC_MSG_TREM), ru32(msg.as_ptr().add(20)));
            wu32(this.add(BAC_MSG_PEER), ru32(msg.as_ptr().add(24)));
            let nv = ru32(msg.as_ptr().add(28)).min(8);
            wu32(this.add(BAC_MSG_NVALS), nv);
            let nl = ru32(msg.as_ptr().add(32)).min(63) as usize;
            crate::bytes_to_sunits(
                this,
                BAC_MSG_NAME_LEN,
                BAC_MSG_NAME,
                63,
                msg.as_ptr().add(36),
                nl,
            );
            for i in 0..8usize {
                let vbase = msg.as_ptr().add(100 + i * 80);
                let dst = this.add(BAC_MSG_VPROP + i * 4);
                wu32(dst, ru32(vbase));
                wu32(this.add(BAC_MSG_VIDX + i * 4), ru32(vbase.add(4)));
                wu32(this.add(BAC_MSG_VTYPE + i * 4), ru32(vbase.add(8)));
                let vl = u16::from_le_bytes([
                    vbase.add(12).read(),
                    vbase.add(13).read(),
                ]) as u32;
                wu32(this.add(BAC_MSG_VLEN + i * 4), vl);
                let cpv = vl.min(64) as usize;
                core::ptr::copy_nonoverlapping(
                    vbase.add(16),
                    this.add(BAC_MSG_VVAL + i * 64),
                    cpv,
                );
                if cpv < 64 {
                    core::ptr::write_bytes(
                        this.add(BAC_MSG_VVAL + i * 64 + cpv),
                        0,
                        64 - cpv,
                    );
                }
            }
        }
        /* E_NOMSG (rc==1) leaves MSG_* untouched */
    }

    /* ENF_POLL held high drains one queued EventNotification per
       scan (ABI v5); ENF_* keep the last popped message on an
       empty queue — twin of the COVPOLL block above */
    if rb(this.add(BAC_ENF_POLL)) && rb(this.add(BAC_LISTENING)) {
        let mut msg = [0u8; 264];
        msg[0..4].copy_from_slice(&264u32.to_le_bytes());
        let f: unsafe extern "C" fn(*const u8, u32, *mut u8) -> i32 =
            core::mem::transmute(bacfn(svc, BAC_SVC_EVENT_POLL));
        let rc = f(svc, ru32(this.add(BAC_LHANDLE)), msg.as_mut_ptr());
        if rc == 0 {
            /* TplcBacnetEventMsg (264 bytes): size @0, kind @4,
               peer_ip @8, process_id @12, initiator @16,
               event_obj @20, timestamp @24, ts_kind @28,
               notify_class @32, priority @36, event_type @40,
               notify_type @44, from_state @48, to_state @52,
               flags @56, msg_text_len @60, msg_text[64] @64,
               values_tag @128, values_len @132, values[128] @136 */
            wu32(this.add(BAC_ENF_KIND), ru32(msg.as_ptr().add(4)));
            wu32(this.add(BAC_ENF_PROC), ru32(msg.as_ptr().add(12)));
            wu32(this.add(BAC_ENF_INIT), ru32(msg.as_ptr().add(16)));
            wu32(this.add(BAC_ENF_EOBJ), ru32(msg.as_ptr().add(20)));
            wu32(this.add(BAC_ENF_TSTAMP), ru32(msg.as_ptr().add(24)));
            wu32(this.add(BAC_ENF_TSKIND), ru32(msg.as_ptr().add(28)));
            wu32(this.add(BAC_ENF_NCLASS), ru32(msg.as_ptr().add(32)));
            wu32(this.add(BAC_ENF_PRIO), ru32(msg.as_ptr().add(36)));
            wu32(this.add(BAC_ENF_ETYPE), ru32(msg.as_ptr().add(40)));
            wu32(this.add(BAC_ENF_NTYPE), ru32(msg.as_ptr().add(44)));
            wu32(this.add(BAC_ENF_FSTATE), ru32(msg.as_ptr().add(48)));
            wu32(this.add(BAC_ENF_TOSTATE), ru32(msg.as_ptr().add(52)));
            wu32(this.add(BAC_ENF_FLAGS), ru32(msg.as_ptr().add(56)));
            let tl = ru32(msg.as_ptr().add(60)).min(63) as usize;
            crate::bytes_to_sunits(
                this,
                BAC_ENF_MTEXT_LEN,
                BAC_ENF_MTEXT,
                63,
                msg.as_ptr().add(64),
                tl,
            );
            wu32(this.add(BAC_ENF_VTAG), ru32(msg.as_ptr().add(128)));
            wu32(this.add(BAC_ENF_VLEN), ru32(msg.as_ptr().add(132)));
            let vl = ru32(msg.as_ptr().add(132)).min(128) as usize;
            core::ptr::copy_nonoverlapping(
                msg.as_ptr().add(136),
                this.add(BAC_ENF_VAL),
                vl,
            );
            if vl < 128 {
                core::ptr::write_bytes(this.add(BAC_ENF_VAL + vl), 0, 128 - vl);
            }
        }
        /* E_NOMSG (rc==1) leaves ENF_* untouched */
    }

    /* ---- ABI v6 Foreign-Device registration ----
       FD_REG rising edge -> bac_fd_register(lh, peer, ttl);
       FD_POLL held high drives bac_fd_poll each scan (collects
       the Result ACK, refreshes before TTL lapse, accepts
       Forwarded-NPDU) and mirrors TplcBacnetFdMsg into FD_* */
    let fd_reg = rb(this.add(BAC_FD_REG));
    let last_fd_reg = rb(this.add(BAC_FD_LAST_REG));
    wb(this.add(BAC_FD_LAST_REG), fd_reg);
    if fd_reg && !last_fd_reg && rb(this.add(BAC_LISTENING)) {
        /* TplcBacnetPeer (20 bytes): host[16] @0, port u16le @16 */
        let hn = crate::rslen(this, BAC_FD_HOST_LEN).min(15);
        let mut peer = [0u8; 20];
        crate::sunits_to_bytes(this, BAC_FD_HOST, peer.as_mut_ptr(), hn);
        let port = ru32(this.add(BAC_FD_PORT)) as u16;
        peer[16..18].copy_from_slice(&port.to_le_bytes());
        let ttl = ru32(this.add(BAC_FD_TTL)).min(65535);
        let f: unsafe extern "C" fn(*const u8, u32, *const u8, u32) -> i32 =
            core::mem::transmute(bacfn(svc, BAC_SVC_FD_REG));
        let rc = f(svc, ru32(this.add(BAC_LHANDLE)), peer.as_ptr(), ttl);
        if rc != 0 {
            wu32(this.add(BAC_ERRID), (-rc) as u32);
        }
    }
    if rb(this.add(BAC_FD_POLL)) && rb(this.add(BAC_LISTENING)) {
        let mut msg = [0u8; 28];
        msg[0..4].copy_from_slice(&28u32.to_le_bytes());
        let f: unsafe extern "C" fn(*const u8, u32, *mut u8) -> i32 =
            core::mem::transmute(bacfn(svc, BAC_SVC_FD_POLL));
        let rc = f(svc, ru32(this.add(BAC_LHANDLE)), msg.as_mut_ptr());
        if rc == 0 {
            /* TplcBacnetFdMsg (28 bytes): size @0, state @4,
               bbmd_ip @8, bbmd_port @12, ttl @16, renew_ms @20,
               last_code @24 */
            wu32(this.add(BAC_FD_STATE), ru32(msg.as_ptr().add(4)));
            wu32(this.add(BAC_FD_BBIP), ru32(msg.as_ptr().add(8)));
            wu32(this.add(BAC_FD_BPORT), ru32(msg.as_ptr().add(12)));
            wu32(this.add(BAC_FD_RTTL), ru32(msg.as_ptr().add(16)));
            wu32(this.add(BAC_FD_RENEW), ru32(msg.as_ptr().add(20)));
            wu32(this.add(BAC_FD_LCODE), ru32(msg.as_ptr().add(24)));
        }
    }

    /* ---- ABI v7 BBMD role ----
       BBMD_EN level change -> bac_bbmd_enable(lh, en); BBMD_POLL
       held high mirrors TplcBacnetBbmdMsg into BBMD_* each scan */
    let bben = rb(this.add(BAC_BBMD_EN));
    let last_bben = rb(this.add(BAC_BBMD_LAST_EN));
    wb(this.add(BAC_BBMD_LAST_EN), bben);
    if bben != last_bben && rb(this.add(BAC_LISTENING)) {
        let f: unsafe extern "C" fn(*const u8, u32, u32) -> i32 =
            core::mem::transmute(bacfn(svc, BAC_SVC_BBMD_ENABLE));
        let rc = f(svc, ru32(this.add(BAC_LHANDLE)), bben as u32);
        if rc != 0 {
            wu32(this.add(BAC_ERRID), (-rc) as u32);
        }
    }
    if rb(this.add(BAC_BBMD_POLL)) && rb(this.add(BAC_LISTENING)) {
        let mut msg = [0u8; 28];
        msg[0..4].copy_from_slice(&28u32.to_le_bytes());
        let f: unsafe extern "C" fn(*const u8, u32, *mut u8) -> i32 =
            core::mem::transmute(bacfn(svc, BAC_SVC_BBMD_POLL));
        let rc = f(svc, ru32(this.add(BAC_LHANDLE)), msg.as_mut_ptr());
        if rc == 0 {
            /* TplcBacnetBbmdMsg (28 bytes): size @0, enabled @4,
               n_fd @8, n_bdt @12, n_fwd @16, n_reg @20,
               last_code @24 */
            wu32(this.add(BAC_BBMD_ENABLED), ru32(msg.as_ptr().add(4)));
            wu32(this.add(BAC_BBMD_NFD), ru32(msg.as_ptr().add(8)));
            wu32(this.add(BAC_BBMD_NBDT), ru32(msg.as_ptr().add(12)));
            wu32(this.add(BAC_BBMD_NFWD), ru32(msg.as_ptr().add(16)));
            wu32(this.add(BAC_BBMD_NREG), ru32(msg.as_ptr().add(20)));
            wu32(this.add(BAC_BBMD_LCODE), ru32(msg.as_ptr().add(24)));
        }
    }

    /* ---- ABI v3 RPM_EXEC transaction ---- */
    let rpm_exec = rb(this.add(BAC_RPM_EXEC));
    let rpm_last = rb(this.add(BAC_RPM_LAST_EXEC));
    wb(this.add(BAC_RPM_LAST_EXEC), rpm_exec);
    if !rb(this.add(BAC_RPM_BUSY)) {
        if rpm_exec && !rpm_last {
            wb(this.add(BAC_RPM_DONE), false);
            wu32(this.add(BAC_RPM_ERRID), 0);
            wi32(this.add(BAC_RPM_STATUS), 0);
            wb(this.add(BAC_RPM_BUSY), true);

            let svc = bacnet_service(ctx);
            if svc.is_null() {
                wb(this.add(BAC_RPM_BUSY), false);
                wb(this.add(BAC_RPM_DONE), true);
                wu32(this.add(BAC_RPM_HANDLE), 0);
                wu32(this.add(BAC_RPM_ERRID), 99);
                wi32(this.add(BAC_RPM_STATUS), -1);
            } else {
                /* TplcBacnetRpmReq (108 bytes): peer @0 (20B),
                   n_specs @20, timeout_ms @24, specs @28
                   (4 x 20B: obj_type@0 obj_inst@4 prop_id@8
                   prop_idx@12 flags@16) */
                let mut req = [0u8; 108];
                let hn = crate::rslen(this, BAC_HOST_LEN).min(15);
                crate::sunits_to_bytes(
                    this,
                    BAC_HOST,
                    req.as_mut_ptr(),
                    hn,
                );
                let port = ru32(this.add(BAC_PORT)) as u16;
                req[16..18].copy_from_slice(&port.to_le_bytes());
                let ns = ru32(this.add(BAC_RPM_N)).min(4);
                req[20..24].copy_from_slice(&ns.to_le_bytes());
                let tns = ri(this.add(BAC_TIMEOUT));
                let tms = if tns > 0 {
                    (tns / 1_000_000).min(60000) as u32
                } else {
                    0
                };
                req[24..28].copy_from_slice(&tms.to_le_bytes());
                for i in 0..ns as usize {
                    let s = req.as_mut_ptr().add(28 + i * 20);
                    wu32(s, ru32(this.add(BAC_RPM_OBJ_TYPE + i * 4)));
                    wu32(s.add(4), ru32(this.add(BAC_RPM_OBJ_INST + i * 4)));
                    wu32(s.add(8), ru32(this.add(BAC_RPM_PROP_ID + i * 4)));
                    let mut fl: u32 = 0;
                    if ru32(this.add(BAC_RPM_HAS_IDX + i * 4)) != 0 {
                        fl |= 1;
                    }
                    wu32(s.add(12), ru32(this.add(BAC_RPM_PROP_IDX + i * 4)));
                    wu32(s.add(16), fl);
                }
                let mut h: u32 = 0;
                let f: unsafe extern "C" fn(*const u8, *const u8, *mut u32) -> i32 =
                    core::mem::transmute(bacfn(svc, BAC_SVC_RPM_BEGIN));
                let rc = f(svc, req.as_ptr(), &mut h);
                if rc != 0 {
                    wb(this.add(BAC_RPM_BUSY), false);
                    wb(this.add(BAC_RPM_DONE), true);
                    wu32(this.add(BAC_RPM_HANDLE), 0);
                    wu32(this.add(BAC_RPM_ERRID), (-rc) as u32);
                    wi32(this.add(BAC_RPM_STATUS), -1);
                } else {
                    wu32(this.add(BAC_RPM_HANDLE), h);
                }
            }
        }
    }
    if rb(this.add(BAC_RPM_BUSY)) {
        let svc = bacnet_service(ctx);
        if svc.is_null() {
            wb(this.add(BAC_RPM_BUSY), false);
            wb(this.add(BAC_RPM_DONE), true);
            wu32(this.add(BAC_RPM_HANDLE), 0);
            wu32(this.add(BAC_RPM_ERRID), 99);
            wi32(this.add(BAC_RPM_STATUS), -1);
        } else {
            /* TplcBacnetRpmMsg (788 bytes): struct_size @0, status
               @4, service @8, apdu @12, n_results @16,
               results @20 (8 x 96: obj_type@0 obj_inst@4
               prop_id@8 prop_idx@12 err_class@16 err_code@20
               val_type@24 val_len@28 val@32) */
            let mut msg = [0u8; 788];
            msg[0..4].copy_from_slice(&788u32.to_le_bytes());
            let f: unsafe extern "C" fn(*const u8, u32, *mut u8) -> i32 =
                core::mem::transmute(bacfn(svc, BAC_SVC_RPM_POLL));
            let rc = f(
                svc,
                ru32(this.add(BAC_RPM_HANDLE)),
                msg.as_mut_ptr(),
            );
            if rc != 0 {
                wb(this.add(BAC_RPM_BUSY), false);
                wb(this.add(BAC_RPM_DONE), true);
                wu32(this.add(BAC_RPM_HANDLE), 0);
                wu32(this.add(BAC_RPM_ERRID), (-rc) as u32);
                wi32(this.add(BAC_RPM_STATUS), -1);
            } else {
                let st = ri32(msg.as_ptr().add(4));
                wi32(this.add(BAC_RPM_STATUS), st);
                wu32(this.add(BAC_RPM_NRES), ru32(msg.as_ptr().add(16)));
                for i in 0..8usize {
                    let rbase = msg.as_ptr().add(20 + i * 96);
                    let dst = this.add(BAC_RPM_R_OTYPE + i * 4);
                    wu32(dst, ru32(rbase));
                    wu32(this.add(BAC_RPM_R_OINST + i * 4), ru32(rbase.add(4)));
                    wu32(this.add(BAC_RPM_R_PROP + i * 4), ru32(rbase.add(8)));
                    wu32(this.add(BAC_RPM_R_IDX + i * 4), ru32(rbase.add(12)));
                    wu32(this.add(BAC_RPM_R_ERR + i * 4), ru32(rbase.add(16)));
                    wu32(this.add(BAC_RPM_R_ERRC + i * 4), ru32(rbase.add(20)));
                    wu32(this.add(BAC_RPM_R_VTYPE + i * 4), ru32(rbase.add(24)));
                    wu32(this.add(BAC_RPM_R_VLEN + i * 4), ru32(rbase.add(28)));
                    let vl = ru32(rbase.add(28)).min(64) as usize;
                    core::ptr::copy_nonoverlapping(
                        rbase.add(32),
                        this.add(BAC_RPM_R_VAL + i * 64),
                        vl,
                    );
                }
                if st != 0 {
                    wb(this.add(BAC_RPM_BUSY), false);
                    wb(this.add(BAC_RPM_DONE), true);
                    wu32(this.add(BAC_RPM_HANDLE), 0);
                }
            }
        }
    }

    /* ---- ABI v4 event/alarm query transaction ---- */
    let evt_exec = rb(this.add(BAC_EVT_EXEC));
    let evt_last = rb(this.add(BAC_EVT_LAST_EXEC));
    wb(this.add(BAC_EVT_LAST_EXEC), evt_exec);
    if !rb(this.add(BAC_EVT_BUSY)) {
        if evt_exec && !evt_last {
            wb(this.add(BAC_EVT_DONE), false);
            wu32(this.add(BAC_EVT_ERRID), 0);
            wi32(this.add(BAC_EVT_STATUS), 0);
            wb(this.add(BAC_EVT_BUSY), true);

            let svc = bacnet_service(ctx);
            if svc.is_null() {
                wb(this.add(BAC_EVT_BUSY), false);
                wb(this.add(BAC_EVT_DONE), true);
                wu32(this.add(BAC_EVT_HANDLE), 0);
                wu32(this.add(BAC_EVT_ERRID), 99);
                wi32(this.add(BAC_EVT_STATUS), -1);
            } else {
                /* TplcBacnetEvtReq (96 bytes): peer @0 (20B),
                   service @20, timeout_ms @24, proc_id @28,
                   obj_type @32, obj_inst @36, event_state @40,
                   tod @44, src_len @48, flags @52, source[32]
                   @56, cur_type @88, cur_inst @92 */
                let mut req = [0u8; 96];
                let hn = crate::rslen(this, BAC_HOST_LEN).min(15);
                crate::sunits_to_bytes(
                    this,
                    BAC_HOST,
                    req.as_mut_ptr(),
                    hn,
                );
                let port = ru32(this.add(BAC_PORT)) as u16;
                req[16..18].copy_from_slice(&port.to_le_bytes());
                req[20..24]
                    .copy_from_slice(&ru32(this.add(BAC_EVT_SVC)).to_le_bytes());
                let tns = ri(this.add(BAC_TIMEOUT));
                let tms = if tns > 0 {
                    (tns / 1_000_000).min(60000) as u32
                } else {
                    0
                };
                req[24..28].copy_from_slice(&tms.to_le_bytes());
                req[28..32]
                    .copy_from_slice(&ru32(this.add(BAC_EVT_PROC)).to_le_bytes());
                req[32..36].copy_from_slice(
                    &ru32(this.add(BAC_EVT_OBJ_TYPE)).to_le_bytes(),
                );
                req[36..40].copy_from_slice(
                    &ru32(this.add(BAC_EVT_OBJ_INST)).to_le_bytes(),
                );
                req[40..44]
                    .copy_from_slice(&ru32(this.add(BAC_EVT_STATE)).to_le_bytes());
                req[44..48]
                    .copy_from_slice(&ru32(this.add(BAC_EVT_TOD)).to_le_bytes());
                let sl = crate::rslen(this, BAC_EVT_SRC).min(31);
                req[48..52].copy_from_slice(&(sl as u32).to_le_bytes());
                let mut fl: u32 = 0;
                if rb(this.add(BAC_EVT_HAS_CURSOR)) {
                    fl |= 1;
                }
                req[52..56].copy_from_slice(&fl.to_le_bytes());
                if sl > 0 {
                    crate::sunits_to_bytes(
                        this,
                        BAC_EVT_SRC + 2,
                        req.as_mut_ptr().add(56),
                        sl,
                    );
                }
                req[88..92].copy_from_slice(
                    &ru32(this.add(BAC_EVT_CUR_TYPE)).to_le_bytes(),
                );
                req[92..96].copy_from_slice(
                    &ru32(this.add(BAC_EVT_CUR_INST)).to_le_bytes(),
                );
                let mut h: u32 = 0;
                let f: unsafe extern "C" fn(*const u8, *const u8, *mut u32) -> i32 =
                    core::mem::transmute(bacfn(svc, BAC_SVC_EVT_BEGIN));
                let rc = f(svc, req.as_ptr(), &mut h);
                if rc != 0 {
                    wb(this.add(BAC_EVT_BUSY), false);
                    wb(this.add(BAC_EVT_DONE), true);
                    wu32(this.add(BAC_EVT_HANDLE), 0);
                    wu32(this.add(BAC_EVT_ERRID), (-rc) as u32);
                    wi32(this.add(BAC_EVT_STATUS), -1);
                } else {
                    wu32(this.add(BAC_EVT_HANDLE), h);
                }
            }
        }
    }
    if rb(this.add(BAC_EVT_BUSY)) {
        let svc = bacnet_service(ctx);
        if svc.is_null() {
            wb(this.add(BAC_EVT_BUSY), false);
            wb(this.add(BAC_EVT_DONE), true);
            wu32(this.add(BAC_EVT_HANDLE), 0);
            wu32(this.add(BAC_EVT_ERRID), 99);
            wi32(this.add(BAC_EVT_STATUS), -1);
        } else {
            /* TplcBacnetEvtMsg (184 bytes): struct_size @0, status
               @4, service @8, apdu @12, n_summaries @16,
               more_events @20, summaries @24 (4 x 40: obj_type@0
               obj_inst@4 event_state@8 acked@12 notify_type@16
               event_enable@20 n_timestamps@24 timestamp@28
               n_priorities@32 priority@36) */
            let mut msg = [0u8; 184];
            msg[0..4].copy_from_slice(&184u32.to_le_bytes());
            let f: unsafe extern "C" fn(*const u8, u32, *mut u8) -> i32 =
                core::mem::transmute(bacfn(svc, BAC_SVC_EVT_POLL));
            let rc = f(
                svc,
                ru32(this.add(BAC_EVT_HANDLE)),
                msg.as_mut_ptr(),
            );
            if rc != 0 {
                wb(this.add(BAC_EVT_BUSY), false);
                wb(this.add(BAC_EVT_DONE), true);
                wu32(this.add(BAC_EVT_HANDLE), 0);
                wu32(this.add(BAC_EVT_ERRID), (-rc) as u32);
                wi32(this.add(BAC_EVT_STATUS), -1);
            } else {
                let st = ri32(msg.as_ptr().add(4));
                wi32(this.add(BAC_EVT_STATUS), st);
                wu32(this.add(BAC_EVT_NSUM), ru32(msg.as_ptr().add(16)));
                wu32(this.add(BAC_EVT_MORE), ru32(msg.as_ptr().add(20)));
                for i in 0..4usize {
                    let sbase = msg.as_ptr().add(24 + i * 40);
                    wu32(
                        this.add(BAC_EVT_S_OTYPE + i * 4),
                        ru32(sbase),
                    );
                    wu32(
                        this.add(BAC_EVT_S_OINST + i * 4),
                        ru32(sbase.add(4)),
                    );
                    wu32(
                        this.add(BAC_EVT_S_STATE + i * 4),
                        ru32(sbase.add(8)),
                    );
                    wu32(
                        this.add(BAC_EVT_S_ACKED + i * 4),
                        ru32(sbase.add(12)),
                    );
                    wu32(
                        this.add(BAC_EVT_S_NTYPE + i * 4),
                        ru32(sbase.add(16)),
                    );
                    wu32(
                        this.add(BAC_EVT_S_NENABLE + i * 4),
                        ru32(sbase.add(20)),
                    );
                    wu32(
                        this.add(BAC_EVT_S_NTSTAMP + i * 4),
                        ru32(sbase.add(24)),
                    );
                    wu32(
                        this.add(BAC_EVT_S_TSTAMP + i * 4),
                        ru32(sbase.add(28)),
                    );
                    wu32(
                        this.add(BAC_EVT_S_NPRIO + i * 4),
                        ru32(sbase.add(32)),
                    );
                    wu32(
                        this.add(BAC_EVT_S_PRIO + i * 4),
                        ru32(sbase.add(36)),
                    );
                }
                if st != 0 {
                    wb(this.add(BAC_EVT_BUSY), false);
                    wb(this.add(BAC_EVT_DONE), true);
                    wu32(this.add(BAC_EVT_HANDLE), 0);
                }
            }
        }
    }
    let exec = rb(this.add(BAC_EXEC));
    let last = rb(this.add(BAC_LAST_EXEC));
    wb(this.add(BAC_LAST_EXEC), exec);

    if !rb(this.add(BAC_BUSY)) {
        if !(exec && !last) {
            return 0;
        }
        // rising edge: arm and begin the transaction
        wb(this.add(BAC_DONE), false);
        wu32(this.add(BAC_ERRID), 0);
        wi32(this.add(BAC_STATUS), 0);
        wb(this.add(BAC_BUSY), true);

        let svc = bacnet_service(ctx);
        if svc.is_null() {
            bac_fail(this, 99);
            return 0;
        }
        /* TplcBacnetReq (316 bytes): func u32le @0, peer.host[16]
        @4, peer.port u16le @20, peer.reserved u16 @22, obj_type
        @24, obj_inst @28, prop_id @32, prop_idx @36, val_type @40,
        flags @44, aux0 @48, aux1 @52, val_len u16 @56, timeout_ms
        u16 @58, val[256] @60 */
        let mut req = [0u8; 316];
        req[0..4].copy_from_slice(&ru32(this.add(BAC_FUNC)).to_le_bytes());
        let hn = crate::rslen(this, BAC_HOST_LEN).min(15);
        crate::sunits_to_bytes(this, BAC_HOST, req.as_mut_ptr().add(4), hn);
        let port = ru32(this.add(BAC_PORT)) as u16;
        req[20..22].copy_from_slice(&port.to_le_bytes());
        req[24..28].copy_from_slice(&ru32(this.add(BAC_OBJ_TYPE)).to_le_bytes());
        req[28..32].copy_from_slice(&ru32(this.add(BAC_OBJ_INST)).to_le_bytes());
        req[32..36].copy_from_slice(&ru32(this.add(BAC_PROP_ID)).to_le_bytes());
        req[36..40].copy_from_slice(&ru32(this.add(BAC_PROP_IDX)).to_le_bytes());
        req[40..44].copy_from_slice(&ru32(this.add(BAC_VAL_TYPE)).to_le_bytes());
        let mut flags: u32 = 0;
        if rb(this.add(BAC_HAS_IDX)) {
            flags |= 1;
        }
        if rb(this.add(BAC_HAS_PRIO)) {
            flags |= 2;
        }
        if rb(this.add(BAC_HAS_RANGE)) {
            flags |= 4;
        }
        req[44..48].copy_from_slice(&flags.to_le_bytes());
        /* aux0 @48: write priority (F_HAS_PRIO) or who-is range
        low (F_HAS_RANGE); aux1 @52: who-is range high */
        if flags & 4 != 0 {
            req[48..52].copy_from_slice(&ru32(this.add(BAC_RANGE_LO)).to_le_bytes());
        } else {
            req[48..52].copy_from_slice(&ru32(this.add(BAC_PRIORITY)).to_le_bytes());
        }
        req[52..56].copy_from_slice(&ru32(this.add(BAC_RANGE_HI)).to_le_bytes());
        req[56..58].copy_from_slice(&(ru32(this.add(BAC_VLEN)).min(256) as u16).to_le_bytes());
        let tns = ri(this.add(BAC_TIMEOUT));
        let tms = if tns > 0 {
            (tns / 1_000_000).min(65535) as u16
        } else {
            0
        };
        req[58..60].copy_from_slice(&tms.to_le_bytes());
        let vlen = ru32(this.add(BAC_VLEN)).min(256) as usize;
        if vlen > 0 {
            core::ptr::copy_nonoverlapping(this.add(BAC_VAL), req.as_mut_ptr().add(60), vlen);
        }
        let mut h: u32 = 0;
        let f: FBacBegin = core::mem::transmute(bacfn(svc, BAC_SVC_BEGIN));
        let rc = f(svc, req.as_ptr(), &mut h);
        if rc != 0 {
            bac_fail(this, (-rc) as u32);
            return 0;
        }
        wu32(this.add(BAC_HANDLE), h);
    }

    if !rb(this.add(BAC_BUSY)) {
        return 0;
    }
    let svc = bacnet_service(ctx);
    if svc.is_null() {
        bac_fail(this, 99);
        return 0;
    }
    /* bac_poll(h, info64, val, val_cap, dev_ids, dev_ips, dev_cap)
    writes straight into the instance block: info -> stack copy
    for scalar fields, payloads -> R_VAL/DEV_ID/DEV_IP. */
    let mut info = [0u8; 64];
    let f: FBacPoll = core::mem::transmute(bacfn(svc, BAC_SVC_POLL));
    let rc = f(
        svc,
        ru32(this.add(BAC_HANDLE)),
        info.as_mut_ptr(),
        this.add(BAC_R_VAL),
        256,
        this.add(BAC_DEV_ID) as *mut u32,
        this.add(BAC_DEV_IP),
        8,
    );
    if rc != 0 {
        bac_fail(this, (-rc) as u32);
        return 0;
    }
    /* TplcBacnetRespInfo (64 bytes): status i32 @0, service @4,
    apdu @8, obj_type @12, obj_inst @16, prop_id @20, val_type
    @24, val_len @28, dev_count @32, dev_vendor @36,
    dev_max_apdu @40, dev_seg @44 */
    let st = ri32(info.as_ptr());
    wi32(this.add(BAC_STATUS), st);
    wu32(this.add(BAC_R_SERVICE), ru32(info.as_ptr().add(4)));
    wu32(this.add(BAC_R_APDU), ru32(info.as_ptr().add(8)));
    wu32(this.add(BAC_R_OBJ_TYPE), ru32(info.as_ptr().add(12)));
    wu32(this.add(BAC_R_OBJ_INST), ru32(info.as_ptr().add(16)));
    wu32(this.add(BAC_R_PROP_ID), ru32(info.as_ptr().add(20)));
    wu32(this.add(BAC_R_VTYPE), ru32(info.as_ptr().add(24)));
    wu32(this.add(BAC_R_VLEN), ru32(info.as_ptr().add(28)));
    wu32(this.add(BAC_DEV_COUNT), ru32(info.as_ptr().add(32)));
    wu32(this.add(BAC_DEV_VENDOR), ru32(info.as_ptr().add(36)));
    wu32(this.add(BAC_DEV_MAX_APDU), ru32(info.as_ptr().add(40)));
    wu32(this.add(BAC_DEV_SEG), ru32(info.as_ptr().add(44)));
    if st != 0 {
        wb(this.add(BAC_BUSY), false);
        wb(this.add(BAC_DONE), true);
        wu32(this.add(BAC_HANDLE), 0);
        wu32(this.add(BAC_ERRID), 0);
    }

    0
}
