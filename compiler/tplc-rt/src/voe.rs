//! tplc-rt builtin FB: voe.
use crate::*;

// FB_Voe — EtherCAT VoE vendor-specific mailbox transact over
// tplc-ecvoe (Tether IO ec.voe.* params on tplc-ec-pump).
// ---------------------------------------------------------------------------

// FB_Voe member offsets (see builtin_fb_layout("FB_Voe")).
pub(crate) const VOE_OP: usize = 0;
pub(crate) const VOE_SLAVE: usize = 4;
pub(crate) const VOE_VTYPE: usize = 8;
pub(crate) const VOE_RLEN: usize = 12;
pub(crate) const VOE_STATUS: usize = 16;
pub(crate) const VOE_ERRID: usize = 20;
pub(crate) const VOE_XLEN: usize = 24;
pub(crate) const VOE_REQ: usize = 28; // u8[114]
pub(crate) const VOE_RSP: usize = 142; // u8[114]

// tplc-ecvoe service vtable offsets (TplcEcVoeService):
// struct_size@0 u32, abi@4 u32, host@8 ptr(8B), voe_transact@16.
pub(crate) const VOE_SVC_TRANSACT: usize = 16;

/// service lookup for "tplc-ecvoe" (10 chars)
pub(crate) unsafe fn ecvoe_service(ctx: *const u8) -> *const u8 {
    let svcs = (ctx.add(CTX_SVC) as *const *const u8).read();
    if svcs.is_null() {
        return core::ptr::null();
    }
    let host = (svcs.add(SVC_HOST) as *const *mut u8).read();
    let gs = core::mem::transmute::<usize, unsafe extern "C" fn(*mut u8, *const u8, u32) -> *mut u8>(
        (svcs.add(SVC_GET_SERVICE) as *const usize).read(),
    );
    gs(host, c"tplc-ecvoe".as_ptr() as *const u8, 10) as *const u8
}

/// `__tplc_rt_FB_Voe` — OP 1 = vendor-specific transact.
/// # Safety
/// `this` must point at a valid instance block of the documented
/// layout; `ctx` at a live `TplcCtx`.
#[no_mangle]
pub unsafe extern "C" fn __tplc_rt_FB_Voe(this: *mut u8, ctx: *mut u8) -> i32 {
    let op = ru32(this.add(VOE_OP));
    wi32(this.add(VOE_STATUS), 0);
    wu32(this.add(VOE_ERRID), 0);
    wu32(this.add(VOE_XLEN), 0);
    if op != 1 {
        wi32(this.add(VOE_STATUS), -1);
        wu32(this.add(VOE_ERRID), 1);
        return 0;
    }
    let svc = ecvoe_service(ctx);
    if svc.is_null() {
        wi32(this.add(VOE_STATUS), -2);
        wu32(this.add(VOE_ERRID), 99);
        return 0;
    }
    let set_rc = |rc: i32| {
        wi32(this.add(VOE_STATUS), rc);
        wu32(this.add(VOE_ERRID), (-rc).max(0) as u32);
    };
    let slave = ru32(this.add(VOE_SLAVE));
    let vtype = (ru32(this.add(VOE_VTYPE)) & 0xFFFF) as u16;
    let rlen = ru32(this.add(VOE_RLEN)).min(114) as u32;
    let mut xlen: u32 = 0;
    let f: unsafe extern "C" fn(*const u8, u32, u16, *const u8, u32,
                                 *mut u8, u32, *mut u32) -> i32 =
        core::mem::transmute((svc.add(VOE_SVC_TRANSACT) as *const usize).read());
    let rc = f(svc, slave, vtype,
               this.add(VOE_REQ), rlen,
               this.add(VOE_RSP), 114, &mut xlen);
    set_rc(rc);
    wu32(this.add(VOE_XLEN), xlen);
    0
}
