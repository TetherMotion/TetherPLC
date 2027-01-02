//! tplc-rt builtin FB: aoe.
use crate::*;

// FB_Aoe — EtherCAT AoE (ADS commands inside AMS headers over
// mailbox) via tplc-ecaoe (Tether IO ec.aoe.* params on tplc-ec-pump).
// ---------------------------------------------------------------------------

// FB_Aoe member offsets (see builtin_fb_layout("FB_Aoe")).
pub(crate) const AOE_OP: usize = 0;
pub(crate) const AOE_SLAVE: usize = 4;
pub(crate) const AOE_CMD: usize = 8;
pub(crate) const AOE_RLEN: usize = 12;
pub(crate) const AOE_STATUS: usize = 16;
pub(crate) const AOE_ERRID: usize = 20;
pub(crate) const AOE_XLEN: usize = 24;
pub(crate) const AOE_AMS: usize = 28;
pub(crate) const AOE_INVOKE: usize = 32;
pub(crate) const AOE_REQ: usize = 36;     // u8[88]
pub(crate) const AOE_RSP: usize = 124;    // u8[160]

// tplc-ecaoe service vtable offsets (TplcEcAoeService):
// struct_size@0 u32, abi@4 u32, host@8 ptr(8B), aoe_service@16.
pub(crate) const AOE_SVC_SERVICE: usize = 16;

/// service lookup for "tplc-ecaoe" (8 chars)
pub(crate) unsafe fn ecaoe_service(ctx: *const u8) -> *const u8 {
    let svcs = (ctx.add(CTX_SVC) as *const *const u8).read();
    if svcs.is_null() {
        return core::ptr::null();
    }
    let host = (svcs.add(SVC_HOST) as *const *mut u8).read();
    let gs = core::mem::transmute::<usize, unsafe extern "C" fn(*mut u8, *const u8, u32) -> *mut u8>(
        (svcs.add(SVC_GET_SERVICE) as *const usize).read(),
    );
    gs(host, c"tplc-ecaoe".as_ptr() as *const u8, 8) as *const u8
}

unsafe fn aoe_set_rc(this: *mut u8, rc: i32) {
    wi32(this.add(AOE_STATUS), rc);
    wu32(this.add(AOE_ERRID), (-rc).max(0) as u32);
}

/// `__tplc_rt_FB_Aoe` — OP 1 = AoE/ADS service transact.
/// # Safety
/// `this` must point at a valid instance block of the documented
/// layout; `ctx` at a live `TplcCtx`.
#[no_mangle]
pub unsafe extern "C" fn __tplc_rt_FB_Aoe(this: *mut u8, ctx: *mut u8) -> i32 {
    let op = ru32(this.add(AOE_OP));
    wi32(this.add(AOE_STATUS), 0);
    wu32(this.add(AOE_ERRID), 0);
    wu32(this.add(AOE_XLEN), 0);
    wu32(this.add(AOE_AMS), 0);
    wu32(this.add(AOE_INVOKE), 0);
    if op != 1 {
        wi32(this.add(AOE_STATUS), -1);
        wu32(this.add(AOE_ERRID), 1);
        return 0;
    }
    let svc = ecaoe_service(ctx);
    if svc.is_null() {
        wi32(this.add(AOE_STATUS), -2);
        wu32(this.add(AOE_ERRID), 99);
        return 0;
    }
    let slave = ru32(this.add(AOE_SLAVE));
    let cmd = ru32(this.add(AOE_CMD)) as u16;
    let rlen = ru32(this.add(AOE_RLEN)).min(88) as u32;
    let mut xlen: u32 = 0;
    let mut ams: u32 = 0;
    let mut inv: u32 = 0;
    let f: unsafe extern "C" fn(*const u8, u32, u16,
                                 *const u8, u32, *mut u8, u32,
                                 *mut u32, *mut u32, *mut u32) -> i32 =
        core::mem::transmute(
            (svc.add(AOE_SVC_SERVICE) as *const usize).read());
    let rc = f(svc, slave, cmd,
               this.add(AOE_REQ), rlen,
               this.add(AOE_RSP), 160, &mut xlen, &mut ams, &mut inv);
    aoe_set_rc(this, rc);
    wu32(this.add(AOE_XLEN), xlen);
    wu32(this.add(AOE_AMS), ams);
    wu32(this.add(AOE_INVOKE), inv);
    0
}
