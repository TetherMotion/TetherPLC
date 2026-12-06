// profinet.st — PROFINET DCP discovery/configuration + cyclic IO
// record exchange for TetherPLC.  Wraps the tplc-profinet host
// service: DCP PDUs (12-byte header + option blocks, FrameID
// 0xFEFD/0xFEFE/0xFEFF, services Get/Set/Identify) over per-port
// UDP transports configured via TPLC_PROFINET_IO (comma-separated
// host:port or udp://host:port endpoints; port index selects the
// endpoint).  On real hardware a Layer-2 Ethertype-0x8892 transport
// is the deployment path; UDP is the tunnel/test transport.
//
// FB_ProfinetMaster is the FBD/IDE-facing block: EXEC rising edge
// runs one synchronous round-trip (do not call every scan). DONE
// pulses on completion; STATUS/ERRID carry the service result.
//
//   tplcc build --library --name Profinet \
//       libraries/profinet/profinet.st -o profinet.tplc

// ========================= FB_ProfinetMaster =========================
// One-shot PROFINET port operation. OP selects the operation:
//   1 = open port (UDP socket + peer)
//   2 = close port
//   3 = service state (STATUS = 1 when ports are configured)
//   4 = DCP Identify (PORT/XID -> NAME/VENDOR/DEVID/ROLE/DEVINST/OEM)
//   5 = DCP Get  (PORT/XID/OPTION/SUB -> OD/DLEN)
//   6 = DCP Set  (PORT/XID/OPTION/SUB/OD[0..DLEN))
//   7 = cyclic IO record exchange (IOOUT[0..DLEN) -> IOIN/DLEN)
//   8 = IOCR cyclic exchange (XID=frame_id, 0=keep default 0x8000;
//       IOOUT[0..DLEN) -> IOIN/DLEN, PNCYC=device cycle counter,
//       PNSTAT=DataStatus byte e.g. 16#35)
//   9 = PNIO-CM AR Connect (DEVOBJ/ACTUUID/ARUUID u8[16] +
//       ARBLK[0..DLEN) connect blocks -> ARBLK res blocks/DLEN,
//       ARSTATE/ARKEY/ARPSTAT filled)
//   10 = PNIO-CM Write   (ARBLK blocks -> ARBLK res, ARPSTAT)
//   11 = PNIO-CM Control (ARBLK blocks -> ARBLK res, ARPSTAT;
//       PrmEnd/AppReady/Release IODControl blocks)
//   12 = PNIO-CM service (XID=timeout_ms; ARSTATE=3 data exchange
//       once the device ApplicationReady is consumed)
//   13 = AR state query (ARSTATE/ARKEY/ARUUID out)
//   14 = PNIO-CM record Read (ARBLK IODReadReq -> ARBLK
//       IODReadRes+record, ARPSTAT)
// AR block payloads are encoded with the PnioCm codec
// (tplc/host/PnioCm.hpp); ARSTATE: 0 idle 1 connected 2 prmEndSent
// 3 dataExchange 4 released. The CM session rides UDP/34964 to the
// port endpoint's host.
// DCP option/suboption constants: OPT_IP=1 (SUB_MAC=1, SUB_IPPARM=2,
// SUB_FULLIP=3), OPT_PROP=2 (SUB_VENDOR=1, SUB_NAME=2, SUB_DEVID=3,
// SUB_ROLE=4, SUB_OPTIONS=5, SUB_ALIAS=6, SUB_INSTANCE=7,
// SUB_OEM=8), OPT_DHCP=3, OPT_CTRL=5.
// STATUS mirrors the tplc-profinet return code (0 ok, -5 malformed
// reply, -7 device block error); ERRID is its magnitude.

FUNCTION_BLOCK FB_ProfinetMaster
VAR_INPUT
    EXEC : BOOL; // rising edge runs one round-trip — do not hold TRUE every scan
    OP : UDINT := 1; // operation selector — see block header (4 identify, 5/6 DCP get/set, 7/8 cyclic IO, 9-14 CM)
    PORT : UDINT := 0; // port index into the TPLC_PROFINET_IO endpoint list
    XID : UDINT := 16#12345; // DCP transaction id / OP 8 frame id / OP 12 timeout ms
    OPTION : UDINT := 0; // DCP option constant — 1 ip, 2 properties, 3 dhcp, 5 control
    SUB : UDINT := 0; // DCP suboption — e.g. OPT_PROP: 1 vendor, 2 name, 3 devid
    DLEN : UDINT := 0;            // write: payload len; read: cap
    OD : ARRAY[0..63] OF BYTE; // DCP get/set payload octets
    IOOUT : ARRAY[0..63] OF BYTE; // cyclic output record sent to the device (OP 7/8)
    DEVOBJ : ARRAY[0..15] OF BYTE;   // OP9: device object UUID
    ACTUUID : ARRAY[0..15] OF BYTE;  // OP9: activity UUID
    ARUUID : ARRAY[0..15] OF BYTE;   // OP9 in / OP13 out
    ARBLK : ARRAY[0..511] OF BYTE;   // OP9-11,14: blocks in/out
END_VAR
VAR_OUTPUT
    DONE : BOOL; // one-scan pulse when the round-trip completes
    STATUS : DINT; // service return code — 0 ok, -5 malformed reply, -7 device block error
    ERRID : UDINT; // magnitude of the STATUS error code
    DLEN_OUT : UDINT; // octets actually returned in the response payload
    NAME : STRING[31]; // device name reported by DCP identify
    VENDOR : UDINT; // vendor id reported by DCP identify
    DEVID : UDINT; // device id reported by DCP identify
    ROLE : UDINT; // device role reported by DCP identify
    DEVINST : UDINT; // device instance reported by DCP identify
    OEM : UDINT; // OEM data reported by DCP identify
    ODDATA : ARRAY[0..63] OF BYTE; // response payload octets of a DCP get
    IOIN : ARRAY[0..63] OF BYTE; // cyclic input record received from the device (OP 7/8)
    PNCYC : UDINT; // device cycle counter of the IOCR exchange
    PNSTAT : UDINT; // DataStatus byte of the IOCR exchange (e.g. 16#35)
    ARSTATE : UDINT; // application-relation state: 0 idle 1 connected 2 prmEndSent 3 dataExchange 4 released
    ARKEY : UDINT; // AR key of the active connect session
    ARPSTAT : UDINT; // PNIO status of the last CM exchange
END_VAR
VAR
    raw : FB_Profinet;
    prevExec : BOOL;
    i : UDINT;
END_VAR
    DONE := FALSE;
    STATUS := 0;
    ERRID := 0;
    DLEN_OUT := 0;
    IF EXEC AND NOT prevExec THEN
        raw.OP := OP;
        raw.PORT := PORT;
        raw.XID := XID;
        raw.OPTION := OPTION;
        raw.SUB := SUB;
        raw.DLEN := DLEN;
        FOR i := 0 TO 63 DO
            raw.OD[i] := OD[i];
            raw.IOOUT[i] := IOOUT[i];
        END_FOR;
        FOR i := 0 TO 15 DO
            raw.DEVOBJ[i] := DEVOBJ[i];
            raw.ACTUUID[i] := ACTUUID[i];
            raw.ARUUID[i] := ARUUID[i];
        END_FOR;
        FOR i := 0 TO 511 DO
            raw.ARBLK[i] := ARBLK[i];
        END_FOR;
        raw();
        STATUS := raw.STATUS;
        ERRID := raw.ERRID;
        DLEN_OUT := raw.DLEN;
        NAME := raw.NAME;
        VENDOR := raw.VENDOR;
        DEVID := raw.DEVID;
        ROLE := raw.ROLE;
        DEVINST := raw.DEVINST;
        OEM := raw.OEM;
        FOR i := 0 TO 63 DO
            ODDATA[i] := raw.OD[i];
            IOIN[i] := raw.IOIN[i];
        END_FOR;
        PNCYC := raw.PNCYC;
        PNSTAT := raw.PNSTAT;
        FOR i := 0 TO 15 DO
            DEVOBJ[i] := raw.DEVOBJ[i];
            ACTUUID[i] := raw.ACTUUID[i];
            ARUUID[i] := raw.ARUUID[i];
        END_FOR;
        FOR i := 0 TO 511 DO
            ARBLK[i] := raw.ARBLK[i];
        END_FOR;
        ARSTATE := raw.ARSTATE;
        ARKEY := raw.ARKEY;
        ARPSTAT := raw.ARPSTAT;
        DONE := TRUE;
    END_IF;
    prevExec := EXEC;
END_FUNCTION_BLOCK
