//! tplc-rt builtin FB: eoe.
use crate::*;

// FB_Eoe — EtherCAT EoE (Ethernet over EtherCAT) over
// tplc-ec-eoe (Tether IO ec.eoe.* params on tplc-ec-pump).
// ---------------------------------------------------------------------------

// FB_Eoe member offsets (see builtin_fb_layout("FB_Eoe")).
pub(crate) const EOE_OP: usize = 0;
pub(crate) const EOE_SLAVE: usize = 4;
pub(crate) const EOE_CMD: usize = 8;
pub(crate) const EOE_PORT: usize = 12;
pub(crate) const EOE_RLEN: usize = 16;
pub(crate) const EOE_FLEN: usize = 20;
pub(crate) const EOE_STATUS: usize = 24;
pub(crate) const EOE_ERRID: usize = 28;
pub(crate) const EOE_XLEN: usize = 32;
pub(crate) const EOE_SRES: usize = 36;
pub(crate) const EOE_TIMEOUT: usize = 40;
pub(crate) const EOE_REQ: usize = 44;     // u8[240]
pub(crate) const EOE_RSP: usize = 284;    // u8[240]
pub(crate) const EOE_FRAME: usize = 524;  // u8[1518]
pub(crate) const EOE_RXFRAME: usize = 2042; // u8[1518]

// tplc-ec-eoe service vtable offsets (TplcEcEoeService):
// struct_size@0 u32, abi@4 u32, host@8 ptr(8B),
// eoe_service@16, eoe_tx@24, eoe_rx@32.
pub(crate) const EOE_SVC_SERVICE: usize = 16;
pub(crate) const EOE_SVC_TX: usize = 24;
pub(crate) const EOE_SVC_RX: usize = 32;

/// service lookup for "tplc-eceoe" (9 chars)
pub(crate) unsafe fn eceoe_service(ctx: *const u8) -> *const u8 {
    let svcs = (ctx.add(CTX_SVC) as *const *const u8).read();
    if svcs.is_null() {
        return core::ptr::null();
    }
    let host = (svcs.add(SVC_HOST) as *const *mut u8).read();
    let gs = core::mem::transmute::<usize, unsafe extern "C" fn(*mut u8, *const u8, u32) -> *mut u8>(
        (svcs.add(SVC_GET_SERVICE) as *const usize).read(),
    );
    gs(host, c"tplc-eceoe".as_ptr() as *const u8, 9) as *const u8
}

unsafe fn set_rc(this: *mut u8, rc: i32) {
    wi32(this.add(EOE_STATUS), rc);
    wu32(this.add(EOE_ERRID), (-rc).max(0) as u32);
}

/// `__tplc_rt_FB_Eoe` — OP 1 = EoE service transact,
/// OP 2 = master->slave Ethernet frame TX, OP 3 = slave->master
/// Ethernet frame RX (blocking until a complete frame or TIMEOUT ms).
/// # Safety
/// `this` must point at a valid instance block of the documented
/// layout; `ctx` at a live `TplcCtx`.
#[no_mangle]
pub unsafe extern "C" fn __tplc_rt_FB_Eoe(this: *mut u8, ctx: *mut u8) -> i32 {
    let op = ru32(this.add(EOE_OP));
    wi32(this.add(EOE_STATUS), 0);
    wu32(this.add(EOE_ERRID), 0);
    wu32(this.add(EOE_XLEN), 0);
    let svc = eceoe_service(ctx);
    if svc.is_null() {
        wi32(this.add(EOE_STATUS), -2);
        wu32(this.add(EOE_ERRID), 99);
        return 0;
    }
    let slave = ru32(this.add(EOE_SLAVE));
    match op {
        1 => {
            let cmd = (ru32(this.add(EOE_CMD)) & 0xFF) as u8;
            let port = (ru32(this.add(EOE_PORT)) & 0xFF) as u8;
            let rlen = ru32(this.add(EOE_RLEN)).min(240) as u32;
            let mut xlen: u32 = 0;
            let mut sres: u16 = 0;
            let f: unsafe extern "C" fn(*const u8, u32, u8, u8,
                                         *const u8, u32, *mut u8, u32,
                                         *mut u32, *mut u16) -> i32 =
                core::mem::transmute(
                    (svc.add(EOE_SVC_SERVICE) as *const usize).read());
            let rc = f(svc, slave, cmd, port,
                       this.add(EOE_REQ), rlen,
                       this.add(EOE_RSP), 240, &mut xlen, &mut sres);
            set_rc(this, rc);
            wu32(this.add(EOE_XLEN), xlen);
            wu32(this.add(EOE_SRES), sres as u32);
        }
        2 => {
            let flen = ru32(this.add(EOE_FLEN)).min(1518) as u32;
            let mut frags: u32 = 0;
            let f: unsafe extern "C" fn(*const u8, u32, *const u8, u32,
                                         *mut u32) -> i32 =
                core::mem::transmute(
                    (svc.add(EOE_SVC_TX) as *const usize).read());
            let rc = f(svc, slave, this.add(EOE_FRAME), flen, &mut frags);
            set_rc(this, rc);
            wu32(this.add(EOE_XLEN), frags);
        }
        3 => {
            let timeout = ru32(this.add(EOE_TIMEOUT));
            let mut xlen: u32 = 0;
            let f: unsafe extern "C" fn(*const u8, u32, *mut u8, u32,
                                         *mut u32, u32) -> i32 =
                core::mem::transmute(
                    (svc.add(EOE_SVC_RX) as *const usize).read());
            let rc = f(svc, slave, this.add(EOE_RXFRAME), 1518,
                       &mut xlen, timeout);
            set_rc(this, rc);
            wu32(this.add(EOE_XLEN), xlen);
        }
        _ => {
            wi32(this.add(EOE_STATUS), -1);
            wu32(this.add(EOE_ERRID), 1);
        }
    }
    0
}
