// tc3_aoe.st — AoE (Automation over EtherCAT / ADS-over-mailbox)
// compat surface.
//
// TwinCAT's AoE support is controller-specific; this file defines
// the native TetherPLC surface over the builtin FB_Aoe
// (tplc-ecaoe host service), which bridges the ec.aoe.* params
// exposed by tplc-ec-pump against a real EtherCAT master.  AoE
// carries ADS commands inside AMS headers on the EtherCAT mailbox
// (MbxHeader type 0x01): every exchange is a single request/
// response transact — there is no AoE-INIT/CONF session handshake
// in this minimal surface.
//
// FB_Aoe (builtin, layout FB_Aoe):
//   OP       1 = AMS service transact (the only op)
//   SLAVE    chain index or station address
//   CMD      ADS service id: 1=READ_DEVICE_INFO 2=READ 3=WRITE
//            4=READ_STATE 5=WRITE_CONTROL 9=READ_WRITE
//   RLEN/REQ ADS command body after the 32-byte AMS header (max 88)
//   outputs  STATUS (service rc, 0 ok / negative error), ERRID,
//            XLEN (reply body bytes), AMS (AMS errorCode),
//            INVOKE (invokeId), RSP (reply body, max 160)
// READ/WRITE-family replies start with ADS errorCode u32 then
// cbLength u32 then data.
// STATUS = -2 means no tplc-ecaoe service (no TPLC_EC_IO endpoint or
// the endpoint does not expose ec.aoe.* params).
//
// SPDX-License-Identifier: Apache-2.0 OR MPL-2.0

// ---- FB_EcAoeService ----------------------------------------------
// One AMS/ADS request/response exchange (op=1).  Execute rising
// edge performs a single blocking transact; outputs are sticky and
// describe the LAST transact.

FUNCTION_BLOCK FB_EcAoeService
VAR_INPUT
    Execute : BOOL;
    nSlaveAddr : UDINT;            // chain index or station address
    nCmd : UDINT;                  // ADS service id (see header)
    nReqLen : UDINT;               // request body bytes used, 0..88
    pReq : ARRAY[0..87] OF BYTE;
END_VAR
VAR_OUTPUT
    bDone : BOOL;
    bError : BOOL;
    nErrId : UDINT;
    nStatus : DINT;
    nAmsErr : UDINT;               // AMS header errorCode (0 = ok)
    nInvoke : UDINT;               // invokeId of the request
    nRspLen : UDINT;
    pRsp : ARRAY[0..159] OF BYTE;
END_VAR
VAR
    raw : FB_Aoe;
    prevEx : BOOL;
    i : INT;
END_VAR
    IF Execute AND NOT prevEx THEN
        raw.OP := 1;
        raw.SLAVE := nSlaveAddr;
        raw.CMD := nCmd;
        raw.RLEN := nReqLen;
        i := 0;
        WHILE i < 88 DO
            raw.REQ[i] := pReq[i];
            i := i + 1;
        END_WHILE;
        raw();
        nStatus := raw.STATUS;
        IF raw.STATUS < 0 THEN
            bError := TRUE;
            bDone := FALSE;
            nErrId := raw.ERRID;
            nAmsErr := 0;
            nInvoke := 0;
            nRspLen := 0;
        ELSE
            bDone := TRUE;
            bError := FALSE;
            nErrId := 0;
            nAmsErr := raw.AMS;
            nInvoke := raw.INVOKE;
            nRspLen := raw.XLEN;
            i := 0;
            WHILE i < 160 DO
                pRsp[i] := raw.RSP[i];
                i := i + 1;
            END_WHILE;
        END_IF;
    END_IF;
    prevEx := Execute;
END_FUNCTION_BLOCK

// ---- FB_EcAoeRead -------------------------------------------------
// ADS READ (cmd 2): body is indexGroup/indexOffset/cbLength u32
// triples.  Reply body is adsError u32 + cbLength u32 + data;
// outputs decode them.  nDataLen max 64 (12-byte request leaves
// 76-byte cap; replies fit the 160-byte RSP).

FUNCTION_BLOCK FB_EcAoeRead
VAR_INPUT
    Execute : BOOL;
    nSlaveAddr : UDINT;
    nIndexGroup : UDINT;
    nIndexOffset : UDINT;
    nDataLen : UDINT;              // bytes to read, 1..64
END_VAR
VAR_OUTPUT
    bDone : BOOL;
    bError : BOOL;
    nErrId : UDINT;
    nStatus : DINT;
    nAdsErr : UDINT;               // ADS errorCode from the slave
    nDataLenOut : UDINT;
    pData : ARRAY[0..63] OF BYTE;
END_VAR
VAR
    x : FB_EcAoeService;
    i : UDINT;
END_VAR
    bDone := FALSE;
    bError := FALSE;
    nErrId := 0;
    nAdsErr := 0;
    nDataLenOut := 0;
    i := 0;
    WHILE i < 64 DO
        pData[i] := 0;
        i := i + 1;
    END_WHILE;
    x.Execute := Execute;
    x.nSlaveAddr := nSlaveAddr;
    x.nCmd := 2;
    x.nReqLen := 12;
    i := 0;
    WHILE i < 88 DO
        x.pReq[i] := 0;
        i := i + 1;
    END_WHILE;
    /* indexGroup / indexOffset / cbLength little-endian u32s */
    x.pReq[0] := UDINT_TO_BYTE(nIndexGroup MOD 256);
    x.pReq[1] := UDINT_TO_BYTE((nIndexGroup / 256) MOD 256);
    x.pReq[2] := UDINT_TO_BYTE((nIndexGroup / 65536) MOD 256);
    x.pReq[3] := UDINT_TO_BYTE(nIndexGroup / 16777216);
    x.pReq[4] := UDINT_TO_BYTE(nIndexOffset MOD 256);
    x.pReq[5] := UDINT_TO_BYTE((nIndexOffset / 256) MOD 256);
    x.pReq[6] := UDINT_TO_BYTE((nIndexOffset / 65536) MOD 256);
    x.pReq[7] := UDINT_TO_BYTE(nIndexOffset / 16777216);
    x.pReq[8] := UDINT_TO_BYTE(nDataLen MOD 256);
    x.pReq[9] := UDINT_TO_BYTE((nDataLen / 256) MOD 256);
    x.pReq[10] := UDINT_TO_BYTE((nDataLen / 65536) MOD 256);
    x.pReq[11] := UDINT_TO_BYTE(nDataLen / 16777216);
    x();
    IF x.bDone THEN
        nStatus := x.nStatus;
        nErrId := x.nErrId;
        IF x.nRspLen >= 8 THEN
            nAdsErr := BYTE_TO_UDINT(x.pRsp[3]) * 16777216 +
                BYTE_TO_UDINT(x.pRsp[2]) * 65536 +
                BYTE_TO_UDINT(x.pRsp[1]) * 256 +
                BYTE_TO_UDINT(x.pRsp[0]);
            /* cbLength u32 at pRsp[4..7], data at pRsp[8..] */
            nDataLenOut := BYTE_TO_UDINT(x.pRsp[7]) * 16777216 +
                BYTE_TO_UDINT(x.pRsp[6]) * 65536 +
                BYTE_TO_UDINT(x.pRsp[5]) * 256 +
                BYTE_TO_UDINT(x.pRsp[4]);
            i := 0;
            WHILE i < 64 AND i < nDataLenOut DO
                pData[i] := x.pRsp[8 + i];
                i := i + 1;
            END_WHILE;
        END_IF;
        IF nAdsErr = 0 AND x.bDone THEN
            bDone := TRUE;
        ELSE
            bError := TRUE;
        END_IF;
    END_IF;
    IF x.bError THEN
        bError := TRUE;
        nErrId := x.nErrId;
        bDone := FALSE;
    END_IF;
END_FUNCTION_BLOCK

// ---- FB_EcAoeWrite ------------------------------------------------
// ADS WRITE (cmd 3): body is indexGroup/indexOffset/cbLength u32
// triples followed by nDataLen data bytes.  nDataLen max 64.
// Reply body is adsError u32 only.

FUNCTION_BLOCK FB_EcAoeWrite
VAR_INPUT
    Execute : BOOL;
    nSlaveAddr : UDINT;
    nIndexGroup : UDINT;
    nIndexOffset : UDINT;
    nDataLen : UDINT;              // bytes to write, 1..64
    pData : ARRAY[0..63] OF BYTE;
END_VAR
VAR_OUTPUT
    bDone : BOOL;
    bError : BOOL;
    nErrId : UDINT;
    nStatus : DINT;
    nAdsErr : UDINT;
END_VAR
VAR
    x : FB_EcAoeService;
    i : UDINT;
END_VAR
    bDone := FALSE;
    bError := FALSE;
    nErrId := 0;
    nAdsErr := 0;
    x.Execute := Execute;
    x.nSlaveAddr := nSlaveAddr;
    x.nCmd := 3;
    x.nReqLen := 12 + nDataLen;
    i := 0;
    WHILE i < 88 DO
        x.pReq[i] := 0;
        i := i + 1;
    END_WHILE;
    x.pReq[0] := UDINT_TO_BYTE(nIndexGroup MOD 256);
    x.pReq[1] := UDINT_TO_BYTE((nIndexGroup / 256) MOD 256);
    x.pReq[2] := UDINT_TO_BYTE((nIndexGroup / 65536) MOD 256);
    x.pReq[3] := UDINT_TO_BYTE(nIndexGroup / 16777216);
    x.pReq[4] := UDINT_TO_BYTE(nIndexOffset MOD 256);
    x.pReq[5] := UDINT_TO_BYTE((nIndexOffset / 256) MOD 256);
    x.pReq[6] := UDINT_TO_BYTE((nIndexOffset / 65536) MOD 256);
    x.pReq[7] := UDINT_TO_BYTE(nIndexOffset / 16777216);
    x.pReq[8] := UDINT_TO_BYTE(nDataLen MOD 256);
    x.pReq[9] := UDINT_TO_BYTE((nDataLen / 256) MOD 256);
    x.pReq[10] := UDINT_TO_BYTE((nDataLen / 65536) MOD 256);
    x.pReq[11] := UDINT_TO_BYTE(nDataLen / 16777216);
    i := 0;
    WHILE i < 64 AND i < nDataLen DO
        x.pReq[12 + i] := pData[i];
        i := i + 1;
    END_WHILE;
    x();
    IF x.bDone THEN
        nStatus := x.nStatus;
        nErrId := x.nErrId;
        IF x.nRspLen >= 4 THEN
            nAdsErr := BYTE_TO_UDINT(x.pRsp[3]) * 16777216 +
                BYTE_TO_UDINT(x.pRsp[2]) * 65536 +
                BYTE_TO_UDINT(x.pRsp[1]) * 256 +
                BYTE_TO_UDINT(x.pRsp[0]);
        ELSE
            nAdsErr := 16#FFFFFFFF;
        END_IF;
        IF nAdsErr = 0 THEN
            bDone := TRUE;
        ELSE
            bError := TRUE;
        END_IF;
    END_IF;
    IF x.bError THEN
        bError := TRUE;
        nErrId := x.nErrId;
        bDone := FALSE;
    END_IF;
END_FUNCTION_BLOCK

// ---- FB_EcAoeDeviceInfo -------------------------------------------
// ADS READ_DEVICE_INFO (cmd 1): no request body.  Reply body is
// adsError u32 + {major u8, minor u8, build u16, name[16]}.

FUNCTION_BLOCK FB_EcAoeDeviceInfo
VAR_INPUT
    Execute : BOOL;
    nSlaveAddr : UDINT;
END_VAR
VAR_OUTPUT
    bDone : BOOL;
    bError : BOOL;
    nErrId : UDINT;
    nStatus : DINT;
    nMajor : UDINT;
    nMinor : UDINT;
    nBuild : UDINT;
    bNameOk : BOOL;               // device name = "EtherCAT Slave"
END_VAR
VAR
    x : FB_EcAoeService;
    nameOk : BOOL;
END_VAR
    bDone := FALSE;
    bError := FALSE;
    nErrId := 0;
    bNameOk := FALSE;
    nMajor := 0; nMinor := 0; nBuild := 0;
    x.Execute := Execute;
    x.nSlaveAddr := nSlaveAddr;
    x.nCmd := 1;
    x.nReqLen := 0;
    x();
    IF x.bDone THEN
        nStatus := x.nStatus;
        nErrId := x.nErrId;
        IF x.nRspLen >= 24 THEN
            nMajor := BYTE_TO_UDINT(x.pRsp[4]);
            nMinor := BYTE_TO_UDINT(x.pRsp[5]);
            nBuild := BYTE_TO_UDINT(x.pRsp[6]) +
                BYTE_TO_UDINT(x.pRsp[7]) * 256;
            /* name[16] at pRsp[8..23] must read "EtherCAT Slave" */
            nameOk := x.pRsp[8] = 69 AND x.pRsp[9] = 116 AND
                x.pRsp[10] = 104 AND x.pRsp[11] = 101 AND
                x.pRsp[12] = 114 AND x.pRsp[13] = 67 AND
                x.pRsp[14] = 65 AND x.pRsp[15] = 84 AND
                x.pRsp[16] = 32 AND x.pRsp[17] = 83 AND
                x.pRsp[18] = 108 AND x.pRsp[19] = 97 AND
                x.pRsp[20] = 118 AND x.pRsp[21] = 101;
        END_IF;
        IF x.nRspLen >= 4 AND
            BYTE_TO_UDINT(x.pRsp[0]) = 0 AND
            BYTE_TO_UDINT(x.pRsp[1]) = 0 AND
            BYTE_TO_UDINT(x.pRsp[2]) = 0 AND
            BYTE_TO_UDINT(x.pRsp[3]) = 0 THEN
            bDone := TRUE;
            bNameOk := nameOk;
        ELSE
            bError := TRUE;
        END_IF;
    END_IF;
    IF x.bError THEN
        bError := TRUE;
        nErrId := x.nErrId;
        bDone := FALSE;
    END_IF;
END_FUNCTION_BLOCK
