// canopen.st — CANopen/CoE object-dictionary access for TetherPLC.
// Wraps the tplc-canopen host service (Tether IO machine.sdo.* —
// CiA 301 SDO upload/download by explicit index; EtherCAT CoE carries
// the CANopen object dictionary, the same protocol CANopen uses on
// CAN). Requires TPLC_CANOPEN_IO (or TPLC_EC_IO / TPLC_MOTION_IO)
// pointing at a tether_io server exposing machine.sdo.* — e.g.
// tether_io_ec_server --session-role technician.
//
// FB_CoSdo is the FBD/IDE-facing block: EXEC rising edge runs one
// synchronous SDO op (a Tether IO round-trip — do not call every
// scan). DONE pulses on completion; STATUS/ERRID/ABORT carry the
// service result and the slave's CoE abort code.
//
//   tplcc build --library --name CanOpen \
//       libraries/canopen/canopen.st -o canopen.tplc

// ============================ FB_CoSdo ============================
// One-shot CiA 301 SDO client. OP selects the operation:
//   1 = upload  (SLAVE/INDEX/SUB -> RDATA/RLEN, cap = DLEN or 256)
//   2 = download(SLAVE/INDEX/SUB/WDATA[0..DLEN) -> slave, VERIFY
//                requests the server-side post-write readback check)
//   3 = service state (STATUS = 0 when the IO endpoint is up)
// STATUS mirrors the tplc-canopen return code (0 ok, -4 = CoE abort
// with ABORT set, -3 = no endpoint, ...); ERRID is its magnitude.

FUNCTION_BLOCK FB_CoSdo
VAR_INPUT
    EXEC : BOOL; // rising edge starts one SDO round-trip — do not hold TRUE every scan
    OP : UDINT := 1; // operation: 1 upload, 2 download, 3 service state
    SLAVE : UDINT := 0; // node/slave index on the bus — 0 = default
    INDEX : UDINT := 0; // object-dictionary index (16 bit, e.g. 16#1018)
    SUB : UDINT := 0; // object-dictionary subindex (8 bit)
    VERIFY : UDINT := 0; // download: TRUE requests a server-side post-write readback check
    DLEN : UDINT := 0;            // write: payload len; read: cap (0=256)
    WDATA : ARRAY[0..255] OF BYTE; // download payload — only the first DLEN octets are sent
END_VAR
VAR_OUTPUT
    DONE : BOOL; // one-scan pulse when the round-trip completes
    STATUS : DINT; // service return code — 0 ok, -4 = CoE abort (see ABORT)
    ERRID : UDINT; // magnitude of the STATUS error code
    ABORT : UDINT; // CiA 301 abort code when the slave rejected the transfer
    RLEN : UDINT; // octets actually read into RDATA (upload)
    RDATA : ARRAY[0..255] OF BYTE; // upload result payload — first RLEN octets valid
END_VAR
VAR
    raw : FB_CanOpen;
    prevExec : BOOL;
    i : UDINT;
END_VAR
    DONE := FALSE;
    STATUS := 0;
    ERRID := 0;
    ABORT := 0;
    RLEN := 0;
    IF EXEC AND NOT prevExec THEN
        raw.OP := OP;
        raw.SLAVE := SLAVE;
        raw.INDEX := INDEX;
        raw.SUB := SUB;
        raw.VERIFY := VERIFY;
        raw.DLEN := DLEN;
        IF OP = 2 THEN
            FOR i := 0 TO 255 DO
                raw.DATA[i] := WDATA[i];
            END_FOR;
        END_IF;
        raw();
        STATUS := raw.STATUS;
        ERRID := raw.ERRID;
        ABORT := raw.ABORT;
        IF OP = 1 THEN
            RLEN := raw.DLEN;
            FOR i := 0 TO 255 DO
                RDATA[i] := raw.DATA[i];
            END_FOR;
        END_IF;
        DONE := TRUE;
    END_IF;
    prevExec := EXEC;
END_FUNCTION_BLOCK
