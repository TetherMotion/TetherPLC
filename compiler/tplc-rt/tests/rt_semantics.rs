//! tplc-rt semantics tests — drives the extern fns against byte blocks,
//! per doc 07 App C waveforms.

use tplc_rt::*;

#[repr(C, align(8))]
struct Ctx([u8; 104]);
impl Ctx {
    fn at(now: i64) -> Self {
        let mut c = Ctx([0; 104]);
        c.0[48..56].copy_from_slice(&now.to_le_bytes());
        c
    }
}
unsafe fn now_ctx(t: i64) -> *const u8 {
    Box::leak(Box::new(Ctx::at(t))).0.as_ptr()
}

#[test]
fn ton_waveform() {
    let mut b = [0u8; 56];
    b[8..16].copy_from_slice(&500i64.to_le_bytes()); // PT
    unsafe {
        let ctx = now_ctx(0);
        __tplc_rt_TON(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 0);
        b[0] = 1; // IN rises at t=0
        __tplc_rt_TON(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 0);
        let ctx = now_ctx(499);
        __tplc_rt_TON(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 0);
        let ctx = now_ctx(500);
        __tplc_rt_TON(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 1, "Q at PT");
        assert_eq!(i64::from_le_bytes(b[24..32].try_into().unwrap()), 500);
        // ET clamps at PT
        let ctx = now_ctx(900);
        __tplc_rt_TON(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(i64::from_le_bytes(b[24..32].try_into().unwrap()), 500);
        // IN falls → reset
        b[0] = 0;
        __tplc_rt_TON(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 0);
        assert_eq!(i64::from_le_bytes(b[24..32].try_into().unwrap()), 0);
    }
}

#[test]
fn tof_waveform() {
    let mut b = [0u8; 56];
    b[8..16].copy_from_slice(&500i64.to_le_bytes());
    unsafe {
        let ctx = now_ctx(0);
        b[0] = 1;
        __tplc_rt_TOF(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 1, "Q high while IN");
        b[0] = 0; // falling edge at t=0
        __tplc_rt_TOF(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 1, "Q holds during off-delay");
        let ctx = now_ctx(499);
        __tplc_rt_TOF(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 1);
        let ctx = now_ctx(500);
        __tplc_rt_TOF(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 0, "Q drops at PT");
    }
}

#[test]
fn tp_pulse() {
    let mut b = [0u8; 56];
    b[8..16].copy_from_slice(&300i64.to_le_bytes());
    unsafe {
        let ctx = now_ctx(0);
        b[0] = 1;
        __tplc_rt_TP(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 1);
        b[0] = 0; // IN can drop; pulse continues
        let ctx = now_ctx(100);
        __tplc_rt_TP(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 1);
        // non-retriggerable: IN back up mid-pulse does not extend
        b[0] = 1;
        let ctx = now_ctx(200);
        __tplc_rt_TP(b.as_mut_ptr(), ctx as *mut u8);
        b[0] = 0;
        let ctx = now_ctx(300);
        __tplc_rt_TP(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 0, "pulse ends at PT");
    }
}

#[test]
fn edge_and_counters() {
    let mut b = [0u8; 8];
    unsafe {
        let ctx = now_ctx(0) as *mut u8;
        b[0] = 1;
        __tplc_rt_R_TRIG(b.as_mut_ptr(), ctx);
        assert_eq!(b[1], 1, "rising edge");
        __tplc_rt_R_TRIG(b.as_mut_ptr(), ctx);
        assert_eq!(b[1], 0, "one cycle only");
        b[0] = 0;
        __tplc_rt_F_TRIG(b.as_mut_ptr(), ctx);
        assert_eq!(b[1], 1, "falling edge");
    }
    let mut c = [0u8; 24];
    c[4..8].copy_from_slice(&3i32.to_le_bytes()); // PV=3
    unsafe {
        let ctx = now_ctx(0) as *mut u8;
        for _ in 0..3 {
            c[0] = 1;
            __tplc_rt_CTU(c.as_mut_ptr(), ctx);
            c[0] = 0;
            __tplc_rt_CTU(c.as_mut_ptr(), ctx);
        }
        assert_eq!(i32::from_le_bytes(c[12..16].try_into().unwrap()), 3);
        assert_eq!(c[8], 1, "QU at CV>=PV");
        c[2] = 1; // R
        __tplc_rt_CTU(c.as_mut_ptr(), ctx);
        assert_eq!(i32::from_le_bytes(c[12..16].try_into().unwrap()), 0);
        assert_eq!(c[8], 0);
        // CTD
        c[2] = 0;
        c[3] = 1; // LD
        __tplc_rt_CTD(c.as_mut_ptr(), ctx);
        assert_eq!(i32::from_le_bytes(c[12..16].try_into().unwrap()), 3);
        c[3] = 0;
        for _ in 0..3 {
            c[1] = 1;
            __tplc_rt_CTD(c.as_mut_ptr(), ctx);
            c[1] = 0;
            __tplc_rt_CTD(c.as_mut_ptr(), ctx);
        }
        assert_eq!(i32::from_le_bytes(c[12..16].try_into().unwrap()), 0);
        assert_eq!(c[9], 1, "QD at CV<=0");
    }
}

#[test]
fn t_retrig_restarts_pulse() {
    let mut b = [0u8; 56];
    b[8..16].copy_from_slice(&300i64.to_le_bytes());
    unsafe {
        let ctx = now_ctx(0);
        b[0] = 1;
        __tplc_rt_T_RETRIG(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 1);
        b[0] = 0;
        let ctx = now_ctx(200);
        __tplc_rt_T_RETRIG(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 1, "pulse continues while IN is low");
        b[0] = 1; // retrigger at t=200 — pulse would have ended at t=300
        let ctx = now_ctx(250);
        __tplc_rt_T_RETRIG(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(i64::from_le_bytes(b[24..32].try_into().unwrap()), 0);
        assert_eq!(b[16], 1);
        b[0] = 0;
        let ctx = now_ctx(549);
        __tplc_rt_T_RETRIG(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 1, "299 after retrigger");
        let ctx = now_ctx(550);
        __tplc_rt_T_RETRIG(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 0, "pulse ends PT after the last retrigger");
    }
}

#[test]
fn t_blink_toggles_every_pt() {
    let mut b = [0u8; 56];
    b[8..16].copy_from_slice(&100i64.to_le_bytes());
    unsafe {
        let ctx = now_ctx(0);
        b[0] = 1;
        __tplc_rt_T_BLINK(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 1, "Q starts high on IN↑");
        let ctx = now_ctx(100);
        __tplc_rt_T_BLINK(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 0, "first toggle at PT");
        assert_eq!(i64::from_le_bytes(b[24..32].try_into().unwrap()), 0);
        let ctx = now_ctx(150);
        __tplc_rt_T_BLINK(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 0);
        assert_eq!(i64::from_le_bytes(b[24..32].try_into().unwrap()), 50);
        let ctx = now_ctx(200);
        __tplc_rt_T_BLINK(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 1, "second toggle at 2×PT");
        b[0] = 0;
        let ctx = now_ctx(250);
        __tplc_rt_T_BLINK(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 0, "IN low forces Q low");
        assert_eq!(i64::from_le_bytes(b[24..32].try_into().unwrap()), 0);
    }
}

#[test]
fn t_watchdog_kick_timeout() {
    let mut b = [0u8; 56];
    b[8..16].copy_from_slice(&500i64.to_le_bytes());
    unsafe {
        // first scan arms the watchdog even with no kick yet
        let ctx = now_ctx(0);
        __tplc_rt_T_WATCHDOG(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 0);
        let ctx = now_ctx(499);
        __tplc_rt_T_WATCHDOG(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 0);
        let ctx = now_ctx(500);
        __tplc_rt_T_WATCHDOG(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 1, "Q at PT without a kick");
        // a kick (rising edge) clears Q and restarts the window
        b[0] = 1;
        let ctx = now_ctx(600);
        __tplc_rt_T_WATCHDOG(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 0);
        b[0] = 0;
        let ctx = now_ctx(1099);
        __tplc_rt_T_WATCHDOG(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 0);
        let ctx = now_ctx(1100);
        __tplc_rt_T_WATCHDOG(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 1, "Q again PT after the kick");
        assert_eq!(i64::from_le_bytes(b[24..32].try_into().unwrap()), 500);
    }
}

#[test]
fn t_accum_sums_on_time() {
    let mut b = [0u8; 48];
    b[8..16].copy_from_slice(&1000i64.to_le_bytes());
    unsafe {
        let ctx = now_ctx(0);
        b[0] = 1;
        __tplc_rt_T_ACCUM(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 0);
        let ctx = now_ctx(400);
        __tplc_rt_T_ACCUM(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(i64::from_le_bytes(b[24..32].try_into().unwrap()), 400);
        // IN low: ET holds, no accumulation
        b[0] = 0;
        let ctx = now_ctx(600);
        __tplc_rt_T_ACCUM(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(i64::from_le_bytes(b[24..32].try_into().unwrap()), 400);
        b[0] = 1;
        let ctx = now_ctx(1000);
        __tplc_rt_T_ACCUM(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(i64::from_le_bytes(b[24..32].try_into().unwrap()), 800);
        let ctx = now_ctx(1100);
        __tplc_rt_T_ACCUM(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(i64::from_le_bytes(b[24..32].try_into().unwrap()), 900);
        assert_eq!(b[16], 0);
        let ctx = now_ctx(1200);
        __tplc_rt_T_ACCUM(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(i64::from_le_bytes(b[24..32].try_into().unwrap()), 1000);
        assert_eq!(b[16], 1, "Q latches at PT");
        // R resets ET and Q; IN is still high so accumulation resumes
        b[1] = 1;
        let ctx = now_ctx(1300);
        __tplc_rt_T_ACCUM(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(b[16], 0);
        assert_eq!(i64::from_le_bytes(b[24..32].try_into().unwrap()), 0);
        b[1] = 0;
        let ctx = now_ctx(1600);
        __tplc_rt_T_ACCUM(b.as_mut_ptr(), ctx as *mut u8);
        assert_eq!(i64::from_le_bytes(b[24..32].try_into().unwrap()), 300);
    }
}

#[test]
fn bistables() {
    let mut b = [0u8; 8];
    unsafe {
        let ctx = now_ctx(0) as *mut u8;
        // SR: set-dominant
        b[2] = 1;
        b[3] = 1; // S1=1, R=1 → set wins
        __tplc_rt_SR(b.as_mut_ptr(), ctx);
        assert_eq!(b[4], 1);
        b[2] = 0;
        __tplc_rt_SR(b.as_mut_ptr(), ctx);
        assert_eq!(b[4], 0, "R clears");
        // RS: reset-dominant
        b[0] = 1;
        b[1] = 1; // S=1, R1=1 → reset wins
        __tplc_rt_RS(b.as_mut_ptr(), ctx);
        assert_eq!(b[4], 0);
        b[1] = 0;
        __tplc_rt_RS(b.as_mut_ptr(), ctx);
        assert_eq!(b[4], 1, "S sets once R1 clears");
    }
}
