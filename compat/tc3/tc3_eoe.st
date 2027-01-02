// tc3_eoe.st — EoE (Ethernet over EtherCAT) compat surface.
//
// TwinCAT's EoE support is controller-specific; this file defines
// the native TetherPLC surface over the builtin FB_Eoe
// (tplc-ec-eoe host service), which bridges the ec.eoe.* params
// exposed by tplc-ec-pump against a real EtherCAT master (ETG.1000.6
// codec: FRAGMENT_DATA tunneling + SET/GET IP/filter services).
//
// FB_Eoe (builtin, layout FB_Eoe):
//   OP       1 = service transact, 2 = TX frame, 3 = RX frame
//   SLAVE    chain index or station address
//   CMD      service type for op=1: 2=SET_IP 4=SET_FILTER 6=GET_IP
//            8=GET_FILTER
//   PORT     EoE port nibble (0..15)
//   RLEN/REQ service request payload after the 4-byte EoE header
//   FLEN/FRAME Ethernet frame for op=2 (no FCS, max 1518)
//   TIMEOUT  op=3 receive timeout in ms
//   outputs  STATUS (service rc, 0 ok / negative error), ERRID,
//            XLEN (reply bytes / fragment count / frame length),
//            SRES (EoE result code), RSP, RXFRAME
// STATUS = -2 means no tplc-ec-eoe service (no TPLC_EC_IO endpoint or
// the endpoint does not expose ec.eoe.* params).
//
// SPDX-License-Identifier: Apache-2.0 OR MPL-2.0

// ---- FB_EcEoeService ----------------------------------------------
// One EoE service request/response exchange (op=1).  Execute rising
// edge performs a single blocking transact; outputs are sticky and
// describe the LAST transact.

FUNCTION_BLOCK FB_EcEoeService
VAR_INPUT
    Execute : BOOL;
    nSlaveAddr : UDINT;            // chain index or station address
    nCmd : UDINT;                  // 2=SET_IP 4=SET_FILTER 6=GET_IP 8=GET_FILTER
    nPort : UDINT;                 // EoE port nibble 0..15
    nReqLen : UDINT;               // request bytes used, 0..240
    pReq : ARRAY[0..239] OF BYTE;
END_VAR
VAR_OUTPUT
    bDone : BOOL;
    bError : BOOL;
    nErrId : UDINT;
    nStatus : DINT;
    nSres : UDINT;                 // EoE result code from the slave
    nRspLen : UDINT;
    pRsp : ARRAY[0..239] OF BYTE;
END_VAR
VAR
    raw : FB_Eoe;
    prevEx : BOOL;
    i : INT;
END_VAR
    IF Execute AND NOT prevEx THEN
        raw.OP := 1;
        raw.SLAVE := nSlaveAddr;
        raw.CMD := nCmd;
        raw.PORT := nPort;
        raw.RLEN := nReqLen;
        i := 0;
        WHILE i < 240 DO
            raw.REQ[i] := pReq[i];
            i := i + 1;
        END_WHILE;
        raw();
        nStatus := raw.STATUS;
        IF raw.STATUS < 0 THEN
            bError := TRUE;
            bDone := FALSE;
            nErrId := raw.ERRID;
            nSres := 0;
            nRspLen := 0;
        ELSE
            bDone := TRUE;
            bError := FALSE;
            nErrId := 0;
            nSres := raw.SRES;
            nRspLen := raw.XLEN;
            i := 0;
            WHILE i < 240 DO
                pRsp[i] := raw.RSP[i];
                i := i + 1;
            END_WHILE;
        END_IF;
    END_IF;
    prevEx := Execute;
END_FUNCTION_BLOCK

// ---- FB_EcEoeGetIp ------------------------------------------------
// GET_IP_PARAM request (cmd 6).  The reply body is flags u8 followed
// by the present fields in spec order MAC[6], IP[4], SUBNET[4],
// GW[4], DNS_IP[4], DNS_NAME[32]; outputs decode what the flags say
// is present (absent fields read as zero).
// IP-style UDINTs are packed big-endian-style dotted quads:
// 192.168.1.100 -> 192*2^24+168*2^16+1*2^8+100.

FUNCTION_BLOCK FB_EcEoeGetIp
VAR_INPUT
    Execute : BOOL;
    nSlaveAddr : UDINT;
END_VAR
VAR_OUTPUT
    bDone : BOOL;
    bError : BOOL;
    nErrId : UDINT;
    nStatus : DINT;
    nFlags : UDINT;
    pMac : ARRAY[0..5] OF BYTE;
    nIp : UDINT;
    nSubnet : UDINT;
    nGw : UDINT;
    nDns : UDINT;
END_VAR
VAR
    x : FB_EcEoeService;
    i, o : INT;
END_VAR
    bDone := FALSE;
    bError := FALSE;
    nErrId := 0;
    nFlags := 0; nIp := 0; nSubnet := 0; nGw := 0; nDns := 0;
    i := 0;
    WHILE i < 6 DO
        pMac[i] := 0;
        i := i + 1;
    END_WHILE;
    x.Execute := Execute;
    x.nSlaveAddr := nSlaveAddr;
    x.nCmd := 6;
    x.nPort := 0;
    x.nReqLen := 0;
    x();
    IF x.bDone AND x.nRspLen >= 1 THEN
        nFlags := BYTE_TO_UDINT(x.pRsp[0]);
        o := 1;
        /* MAC flag 0x01 -> 6 bytes */
        IF (nFlags AND 16#01) <> 0 AND x.nRspLen >= o + 6 THEN
            i := 0;
            WHILE i < 6 DO
                pMac[i] := x.pRsp[o + i];
                i := i + 1;
            END_WHILE;
            o := o + 6;
        END_IF;
        /* IP flag 0x02 -> 4 bytes */
        IF (nFlags AND 16#02) <> 0 AND x.nRspLen >= o + 4 THEN
            nIp := BYTE_TO_UDINT(x.pRsp[o + 3]) * 16777216 +
                BYTE_TO_UDINT(x.pRsp[o + 2]) * 65536 +
                BYTE_TO_UDINT(x.pRsp[o + 1]) * 256 +
                BYTE_TO_UDINT(x.pRsp[o]);
            o := o + 4;
        END_IF;
        /* SUBNET flag 0x04 -> 4 bytes */
        IF (nFlags AND 16#04) <> 0 AND x.nRspLen >= o + 4 THEN
            nSubnet := BYTE_TO_UDINT(x.pRsp[o + 3]) * 16777216 +
                BYTE_TO_UDINT(x.pRsp[o + 2]) * 65536 +
                BYTE_TO_UDINT(x.pRsp[o + 1]) * 256 +
                BYTE_TO_UDINT(x.pRsp[o]);
            o := o + 4;
        END_IF;
        /* GW flag 0x08 -> 4 bytes */
        IF (nFlags AND 16#08) <> 0 AND x.nRspLen >= o + 4 THEN
            nGw := BYTE_TO_UDINT(x.pRsp[o + 3]) * 16777216 +
                BYTE_TO_UDINT(x.pRsp[o + 2]) * 65536 +
                BYTE_TO_UDINT(x.pRsp[o + 1]) * 256 +
                BYTE_TO_UDINT(x.pRsp[o]);
            o := o + 4;
        END_IF;
        /* DNS_IP flag 0x10 -> 4 bytes */
        IF (nFlags AND 16#10) <> 0 AND x.nRspLen >= o + 4 THEN
            nDns := BYTE_TO_UDINT(x.pRsp[o + 3]) * 16777216 +
                BYTE_TO_UDINT(x.pRsp[o + 2]) * 65536 +
                BYTE_TO_UDINT(x.pRsp[o + 1]) * 256 +
                BYTE_TO_UDINT(x.pRsp[o]);
        END_IF;
        bDone := TRUE;
    END_IF;
    IF x.bError THEN
        bError := TRUE;
        nErrId := x.nErrId;
    END_IF;
END_FUNCTION_BLOCK

// ---- FB_EcEoeTx ----------------------------------------------------
// Master->slave Ethernet frame TX (op=2): FRAME is fragmented into
// FRAGMENT_DATA PDUs on SM0; the slave reassembles it.  Fire-and-
// forget — there is no reply.  nFrags reports the fragment count.

FUNCTION_BLOCK FB_EcEoeTx
VAR_INPUT
    Execute : BOOL;
    nSlaveAddr : UDINT;
    nFrameLen : UDINT;             // 1..1518
    pFrame : ARRAY[0..1517] OF BYTE;
END_VAR
VAR_OUTPUT
    bDone : BOOL;
    bError : BOOL;
    nErrId : UDINT;
    nStatus : DINT;
    nFrags : UDINT;
END_VAR
VAR
    raw : FB_Eoe;
    prevEx : BOOL;
    i : INT;
END_VAR
    IF Execute AND NOT prevEx THEN
        raw.OP := 2;
        raw.SLAVE := nSlaveAddr;
        raw.FLEN := nFrameLen;
        i := 0;
        WHILE i < 1518 DO
            raw.FRAME[i] := pFrame[i];
            i := i + 1;
        END_WHILE;
        raw();
        nStatus := raw.STATUS;
        IF raw.STATUS < 0 THEN
            bError := TRUE;
            bDone := FALSE;
            nErrId := raw.ERRID;
            nFrags := 0;
        ELSE
            bDone := TRUE;
            bError := FALSE;
            nErrId := 0;
            nFrags := raw.XLEN;
        END_IF;
    END_IF;
    prevEx := Execute;
END_FUNCTION_BLOCK

// ---- FB_EcEoeRx ----------------------------------------------------
// Slave->master Ethernet frame RX (op=3): blocks up to nTimeout ms
// for a complete reassembled frame; the slave emits unsolicited
// FRAGMENT_DATA PDUs on SM1 which the pump reassembles by frame
// number.  bDone pulses on completion, bTimeout on deadline.

FUNCTION_BLOCK FB_EcEoeRx
VAR_INPUT
    Execute : BOOL;
    nSlaveAddr : UDINT;
    nTimeout : UDINT;              // ms, 0 = service default (2000)
END_VAR
VAR_OUTPUT
    bDone : BOOL;
    bError : BOOL;
    bTimeout : BOOL;
    nErrId : UDINT;
    nStatus : DINT;
    nFrameLen : UDINT;
    pFrame : ARRAY[0..1517] OF BYTE;
END_VAR
VAR
    raw : FB_Eoe;
    prevEx : BOOL;
    i : INT;
END_VAR
    IF Execute AND NOT prevEx THEN
        raw.OP := 3;
        raw.SLAVE := nSlaveAddr;
        raw.TIMEOUT := nTimeout;
        raw();
        nStatus := raw.STATUS;
        bDone := FALSE;
        bTimeout := FALSE;
        IF raw.STATUS = 0 THEN
            bDone := TRUE;
            bError := FALSE;
            nErrId := 0;
            nFrameLen := raw.XLEN;
            i := 0;
            WHILE i < 1518 DO
                pFrame[i] := raw.RXFRAME[i];
                i := i + 1;
            END_WHILE;
        ELSIF raw.STATUS = -5 THEN
            bTimeout := TRUE;
            bError := FALSE;
            nErrId := raw.ERRID;
            nFrameLen := 0;
        ELSE
            bError := TRUE;
            nErrId := raw.ERRID;
            nFrameLen := 0;
        END_IF;
    END_IF;
    prevEx := Execute;
END_FUNCTION_BLOCK
