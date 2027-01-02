//! builtin_fb_layout arms — bacnet/s7 domain.
use super::*;

/* FB_Bacnet — tplc-bacnet service bridge (BACnet/IP client,
TIMEOUT itself. */
pub(super) fn arm_fb_bacnet(off: u64, m: &mut Members) -> u64 {
    let mut push = |o: &mut u64, n: &str, t: Type| {
        let a = t.align();
        *o = (*o + a - 1) & !(a - 1);
        m.insert(n.to_string(), (*o, t.clone()));
        *o += t.size();
    };
    let mut off = off;
    let udint = || Type::Int {
        signed: false,
        bits: 32,
    };
    let dint = || Type::Int {
        signed: true,
        bits: 32,
    };
    let byte = || Type::Int {
        signed: false,
        bits: 8,
    };
    push(&mut off, "HOST", Type::Str { cap: 15 });
    push(&mut off, "PORT", udint());
    push(&mut off, "FUNC", udint());
    push(&mut off, "OBJ_TYPE", udint());
    push(&mut off, "OBJ_INST", udint());
    push(&mut off, "PROP_ID", udint());
    push(&mut off, "HAS_IDX", Type::Bool);
    push(&mut off, "HAS_PRIO", Type::Bool);
    push(&mut off, "HAS_RANGE", Type::Bool);
    push(&mut off, "PROP_IDX", udint());
    push(&mut off, "PRIORITY", udint());
    push(&mut off, "RANGE_LO", udint());
    push(&mut off, "RANGE_HI", udint());
    push(&mut off, "VAL_TYPE", udint());
    push(&mut off, "VLEN", udint());
    push(&mut off, "TIMEOUT", Type::Time);
    push(
        &mut off,
        "VAL",
        Type::Array {
            elem: Box::new(byte()),
            lo: 0,
            hi: 255,
        },
    );
    push(&mut off, "HANDLE", udint());
    push(&mut off, "STATUS", dint());
    push(&mut off, "R_SERVICE", udint());
    push(&mut off, "R_APDU", udint());
    push(&mut off, "R_OBJ_TYPE", udint());
    push(&mut off, "R_OBJ_INST", udint());
    push(&mut off, "R_PROP_ID", udint());
    push(&mut off, "R_VTYPE", udint());
    push(&mut off, "R_VLEN", udint());
    push(
        &mut off,
        "R_VAL",
        Type::Array {
            elem: Box::new(byte()),
            lo: 0,
            hi: 255,
        },
    );
    push(&mut off, "DEV_COUNT", udint());
    push(
        &mut off,
        "DEV_ID",
        Type::Array {
            elem: Box::new(udint()),
            lo: 0,
            hi: 7,
        },
    );
    push(
        &mut off,
        "DEV_IP",
        Type::Array {
            elem: Box::new(byte()),
            lo: 0,
            hi: 31,
        },
    );
    push(&mut off, "DEV_VENDOR", udint());
    push(&mut off, "DEV_MAX_APDU", udint());
    push(&mut off, "DEV_SEG", udint());
    push(&mut off, "ERRID", udint());
    push(&mut off, "EXEC", Type::Bool);
    push(&mut off, "BUSY", Type::Bool);
    push(&mut off, "DONE", Type::Bool);
    push(&mut off, "__last_exec", Type::Bool);
    /* ABI v2 listener surface: persistent UDP socket, SubscribeCOV,
       COV notifications, Who-Has/I-Have */
    let udint8 = || Type::Array {
        elem: Box::new(udint()),
        lo: 0,
        hi: 7,
    };
    let byte64 = || Type::Array {
        elem: Box::new(byte()),
        lo: 0,
        hi: 63,
    };
    push(&mut off, "LPORT", udint());
    push(&mut off, "LHANDLE", udint());
    push(&mut off, "LISTENING", Type::Bool);
    push(&mut off, "LISTEN", Type::Bool);
    push(&mut off, "UNLISTEN", Type::Bool);
    push(&mut off, "__last_listen", Type::Bool);
    push(&mut off, "__last_unlisten", Type::Bool);
    push(&mut off, "COV_LIFE", udint());
    push(&mut off, "COV_CONF", Type::Bool);
    push(&mut off, "SUB_HANDLE", udint());
    push(&mut off, "SUB_BUSY", Type::Bool);
    push(&mut off, "SUB_DONE", Type::Bool);
    push(&mut off, "SUB_STATUS", dint());
    push(&mut off, "COV_SUB", Type::Bool);
    push(&mut off, "__last_covsub", Type::Bool);
    push(&mut off, "WHOHAS", Type::Bool);
    push(&mut off, "__last_whohas", Type::Bool);
    push(&mut off, "COVPOLL", Type::Bool);
    push(&mut off, "__last_covpoll", Type::Bool);
    push(&mut off, "MSG_KIND", udint());
    push(&mut off, "MSG_PROC", udint());
    push(&mut off, "MSG_INIT", udint());
    push(&mut off, "MSG_MON", udint());
    push(&mut off, "MSG_TREM", udint());
    push(&mut off, "MSG_PEER", udint());
    push(&mut off, "MSG_NVALS", udint());
    push(&mut off, "MSG_NAME", Type::Str { cap: 63 });
    push(&mut off, "MSG_VPROP", udint8());
    push(&mut off, "MSG_VIDX", udint8());
    push(&mut off, "MSG_VTYPE", udint8());
    push(&mut off, "MSG_VLEN", udint8());
    push(
        &mut off,
        "MSG_VVAL",
        Type::Array {
            elem: Box::new(byte64()),
            lo: 0,
            hi: 7,
        },
    );
    push(&mut off, "WHONAME", Type::Str { cap: 63 });
    /* ABI v3: ReadPropertyMultiple — spec inputs, result outputs,
       RPM_EXEC/RPM_BUSY/RPM_DONE transaction pins */
    let udint4 = || Type::Array {
        elem: Box::new(udint()),
        lo: 0,
        hi: 3,
    };
    let udint8b = || Type::Array {
        elem: Box::new(udint()),
        lo: 0,
        hi: 7,
    };
    let byte64 = || Type::Array {
        elem: Box::new(byte()),
        lo: 0,
        hi: 63,
    };
    push(&mut off, "RPM_N", udint());
    push(&mut off, "RPM_OBJ_TYPE", udint4());
    push(&mut off, "RPM_OBJ_INST", udint4());
    push(&mut off, "RPM_PROP_ID", udint4());
    push(&mut off, "RPM_HAS_IDX", udint4());
    push(&mut off, "RPM_PROP_IDX", udint4());
    push(&mut off, "RPM_HANDLE", udint());
    push(&mut off, "RPM_STATUS", dint());
    push(&mut off, "RPM_ERRID", udint());
    push(&mut off, "RPM_NRES", udint());
    push(&mut off, "RPM_R_OTYPE", udint8b());
    push(&mut off, "RPM_R_OINST", udint8b());
    push(&mut off, "RPM_R_PROP", udint8b());
    push(&mut off, "RPM_R_IDX", udint8b());
    push(&mut off, "RPM_R_ERR", udint8b());
    push(&mut off, "RPM_R_ERRC", udint8b());
    push(&mut off, "RPM_R_VTYPE", udint8b());
    push(&mut off, "RPM_R_VLEN", udint8b());
    push(&mut off, "RPM_R_VAL", Type::Array {
        elem: Box::new(byte64()),
        lo: 0,
        hi: 7,
    });
    push(&mut off, "RPM_EXEC", Type::Bool);
    push(&mut off, "RPM_BUSY", Type::Bool);
    push(&mut off, "RPM_DONE", Type::Bool);
    push(&mut off, "__last_rpm_exec", Type::Bool);
    /* ABI v4: event/alarm query services — request fields,
       summary outputs, EVT_EXEC/EVT_BUSY/EVT_DONE pins */
    push(&mut off, "EVT_SVC", udint());
    push(&mut off, "EVT_PROC", udint());
    push(&mut off, "EVT_OBJ_TYPE", udint());
    push(&mut off, "EVT_OBJ_INST", udint());
    push(&mut off, "EVT_STATE", udint());
    push(&mut off, "EVT_TOD", udint());
    push(&mut off, "EVT_SRC", Type::Str { cap: 31 });
    push(&mut off, "EVT_HAS_CURSOR", Type::Bool);
    push(&mut off, "EVT_CUR_TYPE", udint());
    push(&mut off, "EVT_CUR_INST", udint());
    push(&mut off, "EVT_HANDLE", udint());
    push(&mut off, "EVT_STATUS", dint());
    push(&mut off, "EVT_ERRID", udint());
    push(&mut off, "EVT_NSUM", udint());
    push(&mut off, "EVT_MORE", udint());
    push(&mut off, "EVT_S_OTYPE", udint4());
    push(&mut off, "EVT_S_OINST", udint4());
    push(&mut off, "EVT_S_STATE", udint4());
    push(&mut off, "EVT_S_ACKED", udint4());
    push(&mut off, "EVT_S_NTYPE", udint4());
    push(&mut off, "EVT_S_NENABLE", udint4());
    push(&mut off, "EVT_S_NTSTAMP", udint4());
    push(&mut off, "EVT_S_TSTAMP", udint4());
    push(&mut off, "EVT_S_NPRIO", udint4());
    push(&mut off, "EVT_S_PRIO", udint4());
    push(&mut off, "EVT_EXEC", Type::Bool);
    push(&mut off, "EVT_BUSY", Type::Bool);
    push(&mut off, "EVT_DONE", Type::Bool);
    push(&mut off, "__last_evt_exec", Type::Bool);
    /* ABI v5: EventNotification drain — ENF_POLL held high pops one
       queued event message per scan into the ENF_* outputs */
    let byte128 = || Type::Array {
        elem: Box::new(byte()),
        lo: 0,
        hi: 127,
    };
    push(&mut off, "ENF_POLL", Type::Bool);
    push(&mut off, "__last_enf_poll", Type::Bool);
    push(&mut off, "ENF_KIND", udint());
    push(&mut off, "ENF_PROC", udint());
    push(&mut off, "ENF_INIT", udint());
    push(&mut off, "ENF_EOBJ", udint());
    push(&mut off, "ENF_TSTAMP", udint());
    push(&mut off, "ENF_TSKIND", udint());
    push(&mut off, "ENF_NCLASS", udint());
    push(&mut off, "ENF_PRIO", udint());
    push(&mut off, "ENF_ETYPE", udint());
    push(&mut off, "ENF_NTYPE", udint());
    push(&mut off, "ENF_FSTATE", udint());
    push(&mut off, "ENF_TOSTATE", udint());
    push(&mut off, "ENF_FLAGS", udint());
    push(&mut off, "ENF_MTEXT", Type::Str { cap: 63 });
    push(&mut off, "ENF_VTAG", udint());
    push(&mut off, "ENF_VLEN", udint());
    push(&mut off, "ENF_VAL", byte128());
    /* ABI v6: Foreign-Device (BBMD) registration — FD_REG is a
       rising-edge exec (register/deregister by FD_TTL, 0 =
       unregister), FD_POLL held high drives the state machine and
       mirrors TplcBacnetFdMsg into FD_* each scan */
    push(&mut off, "FD_REG", Type::Bool);
    push(&mut off, "__last_fd_reg", Type::Bool);
    push(&mut off, "FD_TTL", udint());
    push(&mut off, "FD_HOST", Type::Str { cap: 15 });
    push(&mut off, "FD_PORT", udint());
    push(&mut off, "FD_POLL", Type::Bool);
    push(&mut off, "FD_STATE", udint());
    push(&mut off, "FD_BBIP", udint());
    push(&mut off, "FD_BPORT", udint());
    push(&mut off, "FD_RTTL", udint());
    push(&mut off, "FD_RENEW", udint());
    push(&mut off, "FD_LCODE", udint());
    /* ABI v7: BBMD role — BBMD_EN level change calls
       bac_bbmd_enable(lh, en); BBMD_POLL held high mirrors
       TplcBacnetBbmdMsg into BBMD_* each scan */
    push(&mut off, "BBMD_EN", Type::Bool);
    push(&mut off, "__last_bbmd_en", Type::Bool);
    push(&mut off, "BBMD_POLL", Type::Bool);
    push(&mut off, "BBMD_ENABLED", udint());
    push(&mut off, "BBMD_NFD", udint());
    push(&mut off, "BBMD_NBDT", udint());
    push(&mut off, "BBMD_NFWD", udint());
    push(&mut off, "BBMD_NREG", udint());
    push(&mut off, "BBMD_LCODE", udint());
    off
}

/* FB_Pjlink — tplc-pjlink service bridge (JBMIA PJLink
5=authfail. The service enforces TIMEOUT itself. */
pub(super) fn arm_fb_pjlink(off: u64, m: &mut Members) -> u64 {
    let mut push = |o: &mut u64, n: &str, t: Type| {
        let a = t.align();
        *o = (*o + a - 1) & !(a - 1);
        m.insert(n.to_string(), (*o, t.clone()));
        *o += t.size();
    };
    let mut off = off;
    let udint = || Type::Int {
        signed: false,
        bits: 32,
    };
    let dint = || Type::Int {
        signed: true,
        bits: 32,
    };
    push(&mut off, "HOST", Type::Str { cap: 15 });
    push(&mut off, "PORT", udint());
    push(&mut off, "CLS", udint());
    push(&mut off, "CMD", Type::Str { cap: 4 });
    push(&mut off, "PARAM", Type::Str { cap: 128 });
    push(&mut off, "PASSWORD", Type::Str { cap: 32 });
    push(&mut off, "TIMEOUT", Type::Time);
    push(&mut off, "HANDLE", udint());
    push(&mut off, "STATUS", dint());
    push(&mut off, "ERRID", udint());
    push(&mut off, "R_ERR", dint());
    push(&mut off, "R_CLS", udint());
    push(&mut off, "R_CMD", udint());
    push(&mut off, "R_VLEN", udint());
    push(&mut off, "R_VALUE", Type::Str { cap: 127 });
    push(&mut off, "AUTHED", Type::Bool);
    push(&mut off, "EXEC", Type::Bool);
    push(&mut off, "BUSY", Type::Bool);
    push(&mut off, "DONE", Type::Bool);
    push(&mut off, "__last_exec", Type::Bool);
    off
}

/* FB_S7Conn — tplc-s7 service bridge (Siemens S7comm
into the COTP called TSAP. */
pub(super) fn arm_fb_s7_conn(off: u64, m: &mut Members) -> u64 {
    let mut push = |o: &mut u64, n: &str, t: Type| {
        let a = t.align();
        *o = (*o + a - 1) & !(a - 1);
        m.insert(n.to_string(), (*o, t.clone()));
        *o += t.size();
    };
    let mut off = off;
    let udint = || Type::Int {
        signed: false,
        bits: 32,
    };
    let dint = || Type::Int {
        signed: true,
        bits: 32,
    };
    push(&mut off, "HOST", Type::Str { cap: 15 });
    push(&mut off, "PORT", udint());
    push(&mut off, "RACK", udint());
    push(&mut off, "SLOT", udint());
    push(&mut off, "TIMEOUT", Type::Time);
    push(&mut off, "CONN_HANDLE", udint());
    push(&mut off, "STATUS", dint());
    push(&mut off, "ERRID", udint());
    push(&mut off, "CLOSE", Type::Bool);
    push(&mut off, "EXEC", Type::Bool);
    push(&mut off, "BUSY", Type::Bool);
    push(&mut off, "DONE", Type::Bool);
    push(&mut off, "__last_exec", Type::Bool);
    push(&mut off, "__last_close", Type::Bool);
    off
}

/* FB_S7Io — tplc-s7 service bridge for one Read Var /
error word. One outstanding transaction per connection. */
pub(super) fn arm_fb_s7_io(off: u64, m: &mut Members) -> u64 {
    let mut push = |o: &mut u64, n: &str, t: Type| {
        let a = t.align();
        *o = (*o + a - 1) & !(a - 1);
        m.insert(n.to_string(), (*o, t.clone()));
        *o += t.size();
    };
    let mut off = off;
    let udint = || Type::Int {
        signed: false,
        bits: 32,
    };
    let dint = || Type::Int {
        signed: true,
        bits: 32,
    };
    let byte = || Type::Int {
        signed: false,
        bits: 8,
    };
    push(&mut off, "CONN_HANDLE", udint());
    push(&mut off, "MODE", udint());
    push(&mut off, "AREA", udint());
    push(&mut off, "DB", udint());
    push(&mut off, "BYTE_OFF", udint());
    push(&mut off, "BIT_ACCESS", Type::Bool);
    push(&mut off, "BIT_NO", udint());
    push(&mut off, "LEN", udint());
    push(&mut off, "TIMEOUT", Type::Time);
    push(&mut off, "HANDLE", udint());
    push(&mut off, "STATUS", dint());
    push(&mut off, "ITEM_RC", udint());
    push(&mut off, "DATA_LEN", udint());
    push(&mut off, "ERRID", udint());
    push(
        &mut off,
        "DATA",
        Type::Array {
            elem: Box::new(byte()),
            lo: 0,
            hi: 239,
        },
    );
    push(
        &mut off,
        "R_DATA",
        Type::Array {
            elem: Box::new(byte()),
            lo: 0,
            hi: 239,
        },
    );
    push(&mut off, "EXEC", Type::Bool);
    push(&mut off, "BUSY", Type::Bool);
    push(&mut off, "DONE", Type::Bool);
    push(&mut off, "__last_exec", Type::Bool);
    off
}

/* FB_S5Conn — tplc-s5 service bridge (Siemens S5, RK512
PORT 0 = 102, TIMEOUT bounds the connect. */
pub(super) fn arm_fb_s5_conn(off: u64, m: &mut Members) -> u64 {
    let mut push = |o: &mut u64, n: &str, t: Type| {
        let a = t.align();
        *o = (*o + a - 1) & !(a - 1);
        m.insert(n.to_string(), (*o, t.clone()));
        *o += t.size();
    };
    let mut off = off;
    let udint = || Type::Int {
        signed: false,
        bits: 32,
    };
    let dint = || Type::Int {
        signed: true,
        bits: 32,
    };
    push(&mut off, "HOST", Type::Str { cap: 15 });
    push(&mut off, "PORT", udint());
    push(&mut off, "TIMEOUT", Type::Time);
    push(&mut off, "CONN_HANDLE", udint());
    push(&mut off, "STATUS", dint());
    push(&mut off, "ERRID", udint());
    push(&mut off, "CLOSE", Type::Bool);
    push(&mut off, "EXEC", Type::Bool);
    push(&mut off, "BUSY", Type::Bool);
    push(&mut off, "DONE", Type::Bool);
    push(&mut off, "__last_exec", Type::Bool);
    push(&mut off, "__last_close", Type::Bool);
    off
}

/* FB_S5Io — tplc-s5 service bridge for one RK512 FETCH
connection. */
pub(super) fn arm_fb_s5_io(off: u64, m: &mut Members) -> u64 {
    let mut push = |o: &mut u64, n: &str, t: Type| {
        let a = t.align();
        *o = (*o + a - 1) & !(a - 1);
        m.insert(n.to_string(), (*o, t.clone()));
        *o += t.size();
    };
    let mut off = off;
    let udint = || Type::Int {
        signed: false,
        bits: 32,
    };
    let dint = || Type::Int {
        signed: true,
        bits: 32,
    };
    let byte = || Type::Int {
        signed: false,
        bits: 8,
    };
    push(&mut off, "CONN_HANDLE", udint());
    push(&mut off, "MODE", udint());
    push(&mut off, "DB", udint());
    push(&mut off, "BYTE_OFF", udint());
    push(&mut off, "LEN", udint());
    push(&mut off, "TIMEOUT", Type::Time);
    push(&mut off, "HANDLE", udint());
    push(&mut off, "STATUS", dint());
    push(&mut off, "ERRID", udint());
    push(&mut off, "DATA_LEN", udint());
    push(
        &mut off,
        "DATA",
        Type::Array {
            elem: Box::new(byte()),
            lo: 0,
            hi: 509,
        },
    );
    push(
        &mut off,
        "R_DATA",
        Type::Array {
            elem: Box::new(byte()),
            lo: 0,
            hi: 509,
        },
    );
    push(&mut off, "EXEC", Type::Bool);
    push(&mut off, "BUSY", Type::Bool);
    push(&mut off, "DONE", Type::Bool);
    push(&mut off, "__last_exec", Type::Bool);
    off
}
