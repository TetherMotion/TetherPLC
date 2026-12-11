//! tplc-rt builtin FB: std fb.
use crate::*;

/* ---------------- timers (shared block) ---------------- */

/// TON: IN↑ captures start; while IN, ET=min(now-start,PT), Q=(ET>=PT).
#[no_mangle]
/// # Safety
/// `this` must point at a valid instance block of the
/// documented layout; `ctx` at a live `TplcCtx`.
pub unsafe extern "C" fn __tplc_rt_TON(this: *mut u8, ctx: *mut u8) -> i32 {
    let inn = rb(this);
    let pt = ri(this.add(8));
    let last = rb(this.add(32));
    let now = now_ns(ctx);
    if inn && !last {
        wi(this.add(40), now);
    }
    let (q, et) = if inn {
        let el = now - ri(this.add(40));
        (el >= pt, el.min(pt))
    } else {
        (false, 0)
    };
    wb(this.add(16), q);
    wi(this.add(24), et);
    wb(this.add(32), inn);
    0
}

/// TOF: IN → Q=1 immediately, ET=0; IN↓ starts off-timer, Q drops at PT.
#[no_mangle]
/// # Safety
/// `this` must point at a valid instance block of the
/// documented layout; `ctx` at a live `TplcCtx`.
pub unsafe extern "C" fn __tplc_rt_TOF(this: *mut u8, ctx: *mut u8) -> i32 {
    let inn = rb(this);
    let pt = ri(this.add(8));
    let last = rb(this.add(32));
    let now = now_ns(ctx);
    if inn {
        wb(this.add(16), true);
        wi(this.add(24), 0);
        wb(this.add(48), false); // off-running cancelled
    } else {
        if last {
            wi(this.add(40), now); // falling edge: capture off-start
            wb(this.add(48), true);
        }
        if rb(this.add(48)) {
            let et = (now - ri(this.add(40))).min(pt);
            wi(this.add(24), et);
            if et >= pt {
                wb(this.add(16), false);
                wb(this.add(48), false);
            }
        }
    }
    wb(this.add(32), inn);
    0
}

/// TP: IN↑ starts a non-retriggerable PT pulse; Q high until ET>=PT.
#[no_mangle]
/// # Safety
/// `this` must point at a valid instance block of the
/// documented layout; `ctx` at a live `TplcCtx`.
pub unsafe extern "C" fn __tplc_rt_TP(this: *mut u8, ctx: *mut u8) -> i32 {
    let inn = rb(this);
    let pt = ri(this.add(8));
    let last = rb(this.add(32));
    let now = now_ns(ctx);
    if inn && !last && !rb(this.add(48)) {
        wb(this.add(48), true);
        wi(this.add(40), now);
        wb(this.add(16), true);
    }
    if rb(this.add(48)) {
        let et = (now - ri(this.add(40))).min(pt);
        wi(this.add(24), et);
        if et >= pt {
            wb(this.add(16), false);
            wb(this.add(48), false);
        }
    }
    wb(this.add(32), inn);
    0
}

/// T_RETRIG: like TP, but every rising edge of IN restarts the PT pulse.
#[no_mangle]
/// # Safety
/// `this` must point at a valid instance block of the
/// documented layout; `ctx` at a live `TplcCtx`.
pub unsafe extern "C" fn __tplc_rt_T_RETRIG(this: *mut u8, ctx: *mut u8) -> i32 {
    let inn = rb(this);
    let pt = ri(this.add(8));
    let last = rb(this.add(32));
    let now = now_ns(ctx);
    if inn && !last {
        wb(this.add(48), true);
        wi(this.add(40), now);
        wb(this.add(16), true);
    }
    if rb(this.add(48)) {
        let et = (now - ri(this.add(40))).min(pt);
        wi(this.add(24), et);
        if et >= pt {
            wb(this.add(16), false);
            wb(this.add(48), false);
        }
    }
    wb(this.add(32), inn);
    0
}

/// T_BLINK: while IN is TRUE, Q toggles every PT; ET counts since the last edge.
#[no_mangle]
/// # Safety
/// `this` must point at a valid instance block of the
/// documented layout; `ctx` at a live `TplcCtx`.
pub unsafe extern "C" fn __tplc_rt_T_BLINK(this: *mut u8, ctx: *mut u8) -> i32 {
    let inn = rb(this);
    let pt = ri(this.add(8));
    let last = rb(this.add(32));
    let now = now_ns(ctx);
    if inn && !last {
        wb(this.add(48), true);
        wi(this.add(40), now);
        wb(this.add(16), true);
    }
    let mut et = 0i64;
    if inn && rb(this.add(48)) {
        let start = ri(this.add(40));
        if pt > 0 {
            let mut el = now.saturating_sub(start).max(0);
            let periods = el / pt;
            if periods > 0 {
                if periods % 2 != 0 {
                    wb(this.add(16), !rb(this.add(16)));
                }
                wi(this.add(40), start + periods * pt);
                el -= periods * pt;
            }
            et = el.min(pt);
        } else {
            wb(this.add(16), !rb(this.add(16)));
            wi(this.add(40), now);
        }
    } else if !inn {
        wb(this.add(16), false);
        wb(this.add(48), false);
    }
    wi(this.add(24), et);
    wb(this.add(32), inn);
    0
}

/// T_WATCHDOG: Q goes TRUE when IN has not produced a rising edge for PT.
#[no_mangle]
/// # Safety
/// `this` must point at a valid instance block of the
/// documented layout; `ctx` at a live `TplcCtx`.
pub unsafe extern "C" fn __tplc_rt_T_WATCHDOG(this: *mut u8, ctx: *mut u8) -> i32 {
    let inn = rb(this);
    let pt = ri(this.add(8));
    let last = rb(this.add(32));
    let now = now_ns(ctx);
    if !rb(this.add(48)) {
        wi(this.add(40), now);
        wb(this.add(48), true);
    }
    if inn && !last {
        wi(this.add(40), now);
        wb(this.add(16), false);
    }
    let el = now.saturating_sub(ri(this.add(40))).max(0);
    let et = el.min(pt);
    wi(this.add(24), et);
    wb(this.add(16), el >= pt);
    wb(this.add(32), inn);
    0
}

/// T_ACCUM: ET accumulates scan time while IN is TRUE; R resets. Q latches at PT.
#[no_mangle]
/// # Safety
/// `this` must point at a valid instance block of the
/// documented layout; `ctx` at a live `TplcCtx`.
pub unsafe extern "C" fn __tplc_rt_T_ACCUM(this: *mut u8, ctx: *mut u8) -> i32 {
    let now = now_ns(ctx);
    let dt = if rb(this.add(40)) {
        now.saturating_sub(ri(this.add(32))).max(0)
    } else {
        0
    };
    let inn = rb(this);
    let rst = rb(this.add(1));
    let pt = ri(this.add(8)).max(0);
    let mut et = ri(this.add(24));
    if rst {
        et = 0;
        wb(this.add(16), false);
    } else {
        if inn {
            et = et.saturating_add(dt).min(pt);
        }
        wb(this.add(16), et >= pt);
    }
    wi(this.add(24), et);
    wi(this.add(32), now);
    wb(this.add(40), true);
    0
}

/* ---------------- edge detectors ---------------- */

#[no_mangle]
/// # Safety
/// `this` must point at a valid instance block of the
/// documented layout; `ctx` at a live `TplcCtx`.
pub unsafe extern "C" fn __tplc_rt_R_TRIG(this: *mut u8, _ctx: *mut u8) -> i32 {
    let clk = rb(this);
    let last = rb(this.add(2));
    wb(this.add(1), clk && !last);
    wb(this.add(2), clk);
    0
}

#[no_mangle]
/// # Safety
/// `this` must point at a valid instance block of the
/// documented layout; `ctx` at a live `TplcCtx`.
pub unsafe extern "C" fn __tplc_rt_F_TRIG(this: *mut u8, _ctx: *mut u8) -> i32 {
    let clk = rb(this);
    let last = rb(this.add(2));
    wb(this.add(1), !clk && last);
    wb(this.add(2), clk);
    0
}

/* ---------------- counters ---------------- */

pub(crate) unsafe fn ctud_step(this: *mut u8) {
    let cu = rb(this);
    let cd = rb(this.add(1));
    let r = rb(this.add(2));
    let ld = rb(this.add(3));
    let pv = ri32(this.add(4));
    let cu_last = rb(this.add(16));
    let cd_last = rb(this.add(17));
    let mut cv = ri32(this.add(12));
    if ld {
        cv = pv;
    }
    if r {
        cv = 0;
    }
    if !r && !ld {
        if cu && !cu_last {
            cv = cv.saturating_add(1);
        }
        if cd && !cd_last {
            cv = cv.saturating_sub(1);
        }
    }
    wi32(this.add(12), cv);
    wb(this.add(8), cv >= pv); // QU
    wb(this.add(9), cv <= 0); // QD
    wb(this.add(16), cu);
    wb(this.add(17), cd);
}

#[no_mangle]
/// # Safety
/// `this` must point at a valid instance block of the
/// documented layout; `ctx` at a live `TplcCtx`.
pub unsafe extern "C" fn __tplc_rt_CTU(this: *mut u8, _ctx: *mut u8) -> i32 {
    ctud_step(this);
    0
}
#[no_mangle]
/// # Safety
/// `this` must point at a valid instance block of the
/// documented layout; `ctx` at a live `TplcCtx`.
pub unsafe extern "C" fn __tplc_rt_CTD(this: *mut u8, _ctx: *mut u8) -> i32 {
    ctud_step(this);
    0
}
#[no_mangle]
/// # Safety
/// `this` must point at a valid instance block of the
/// documented layout; `ctx` at a live `TplcCtx`.
pub unsafe extern "C" fn __tplc_rt_CTUD(this: *mut u8, _ctx: *mut u8) -> i32 {
    ctud_step(this);
    0
}

/* ---------------- bistables ---------------- */

/// SR: set-dominant (S1 wins over R).
#[no_mangle]
/// # Safety
/// `this` must point at a valid instance block of the
/// documented layout; `ctx` at a live `TplcCtx`.
pub unsafe extern "C" fn __tplc_rt_SR(this: *mut u8, _ctx: *mut u8) -> i32 {
    let s1 = rb(this.add(2));
    let r = rb(this.add(3));
    let q1 = if s1 {
        true
    } else if r {
        false
    } else {
        rb(this.add(4))
    };
    wb(this.add(4), q1);
    0
}

/// RS: reset-dominant (R1 wins over S).
#[no_mangle]
/// # Safety
/// `this` must point at a valid instance block of the
/// documented layout; `ctx` at a live `TplcCtx`.
pub unsafe extern "C" fn __tplc_rt_RS(this: *mut u8, _ctx: *mut u8) -> i32 {
    let s = rb(this);
    let r1 = rb(this.add(1));
    let q1 = if r1 {
        false
    } else if s {
        true
    } else {
        rb(this.add(4))
    };
    wb(this.add(4), q1);
    0
}
