// tc3_voe.st — VoE (Vendor-specific over EtherCAT) compat surface.
//
// TwinCAT exposes no VoE function blocks, so this file defines the
// native TetherPLC surface over the builtin FB_Voe (tplc-ecvoe host
// service), which bridges the ec.voe.* params exposed by
// tplc-ec-pump against a real EtherCAT master.  The emulated Beckhoff
// fleet (Tether beckhoff_slave_chain) answers the vendorTypes
// registered by its VoE mailbox handler: 0x0001 echo, 0x0002 device
// info, 0x0003 debug command, 0x0004 firmware update, 0x0005
// configuration.
//
// FB_Voe (builtin, layout FB_Voe):
//   OP      1 = transact
//   SLAVE   chain index or station address
//   VTYPE   VoE vendorType sub-code
//   RLEN    request payload bytes used (REQ beyond RLEN ignored)
//   REQ     request payload after the 8-byte VoE header, BYTE[114]
//   outputs STATUS (service rc, 0 ok / negative error), ERRID,
//           XLEN, RSP BYTE[114]
// STATUS = -2 means no tplc-ecvoe service (no TPLC_EC_IO endpoint or
// the endpoint does not expose ec.voe.* params).
//
// SPDX-License-Identifier: Apache-2.0 OR MPL-2.0

// ---- FB_EcVoeTransact --------------------------------------------
// One vendor-specific request/response exchange.  Execute rising
// edge performs a single blocking transact; bDone pulses, bError
// latches on service failure.  pReq/pRsp are the opaque payloads
// after the VoE header (max 114 bytes).

FUNCTION_BLOCK FB_EcVoeTransact
VAR_INPUT
    Execute : BOOL;
    nSlaveAddr : UDINT;            // chain index or station address
    nVendorType : UDINT;           // VoE vendorType (0..65535)
    nReqLen : UDINT;               // request bytes used, 0..114
    pReq : ARRAY[0..113] OF BYTE;
END_VAR
VAR_OUTPUT
    bDone : BOOL;
    bError : BOOL;
    nErrId : UDINT;
    nStatus : DINT;
    nRspLen : UDINT;
    pRsp : ARRAY[0..113] OF BYTE;
END_VAR
VAR
    raw : FB_Voe;
    prevEx : BOOL;
    i : INT;
END_VAR
    // outputs are sticky: they describe the LAST transact and hold
    // until the next Execute edge (same convention as ec.soex.result)
    IF Execute AND NOT prevEx THEN
        raw.OP := 1;
        raw.SLAVE := nSlaveAddr;
        raw.VTYPE := nVendorType;
        raw.RLEN := nReqLen;
        i := 0;
        WHILE i < 114 DO
            raw.REQ[i] := pReq[i];
            i := i + 1;
        END_WHILE;
        raw();
        nStatus := raw.STATUS;
        IF raw.STATUS < 0 THEN
            bError := TRUE;
            bDone := FALSE;
            nErrId := raw.ERRID;
            nRspLen := 0;
        ELSE
            bDone := TRUE;
            bError := FALSE;
            nErrId := 0;
            nRspLen := raw.XLEN;
            i := 0;
            WHILE i < 114 DO
                pRsp[i] := raw.RSP[i];
                i := i + 1;
            END_WHILE;
        END_IF;
    END_IF;
    prevEx := Execute;
END_FUNCTION_BLOCK

// ---- FB_EcVoeEcho ------------------------------------------------
// vendorType 0x0001 echo: the slave returns the request payload
// unchanged — the canonical VoE smoke test.

FUNCTION_BLOCK FB_EcVoeEcho
VAR_INPUT
    Execute : BOOL;
    nSlaveAddr : UDINT;
    nReqLen : UDINT;               // 0..114
    pReq : ARRAY[0..113] OF BYTE;
END_VAR
VAR_OUTPUT
    bDone : BOOL;
    bError : BOOL;
    nErrId : UDINT;
    nRspLen : UDINT;
    pRsp : ARRAY[0..113] OF BYTE;
END_VAR
VAR
    x : FB_EcVoeTransact;
    i : INT;
END_VAR
    x.Execute := Execute;
    x.nSlaveAddr := nSlaveAddr;
    x.nVendorType := 1;
    x.nReqLen := nReqLen;
    i := 0;
    WHILE i < 114 DO
        x.pReq[i] := pReq[i];
        i := i + 1;
    END_WHILE;
    x();
    bDone := x.bDone;
    bError := x.bError;
    nErrId := x.nErrId;
    nRspLen := x.nRspLen;
    i := 0;
    WHILE i < 114 DO
        pRsp[i] := x.pRsp[i];
        i := i + 1;
    END_WHILE;
END_FUNCTION_BLOCK

// ---- FB_EcVoeDeviceInfo ------------------------------------------
// vendorType 0x0002 device info: no request; the response is the
// slave's packed DeviceInfo record (4xu32 LE + name[32] +
// fw[16] + hw[16], 80 bytes).  The u32 fields are decoded; the
// ASCII fields are exposed as raw NUL-padded byte arrays (this
// dialect has no byte->char string builder).

FUNCTION_BLOCK FB_EcVoeDeviceInfo
VAR_INPUT
    Execute : BOOL;
    nSlaveAddr : UDINT;
END_VAR
VAR_OUTPUT
    bDone : BOOL;
    bError : BOOL;
    nErrId : UDINT;
    nVendorId : UDINT;
    nProductCode : UDINT;
    nRevision : UDINT;
    nSerial : UDINT;
    pDeviceName : ARRAY[0..31] OF BYTE;
    pFirmware : ARRAY[0..15] OF BYTE;
    pHardware : ARRAY[0..15] OF BYTE;
END_VAR
VAR
    x : FB_EcVoeTransact;
    i : INT;
END_VAR
    bDone := FALSE;
    bError := FALSE;
    nErrId := 0;
    x.Execute := Execute;
    x.nSlaveAddr := nSlaveAddr;
    x.nVendorType := 2;
    x.nReqLen := 0;
    x();
    IF x.bDone AND x.nRspLen >= 80 THEN
        /* u32 LE fields at payload offsets 0/4/8/12 */
        nVendorId := BYTE_TO_UDINT(x.pRsp[0]) + BYTE_TO_UDINT(x.pRsp[1]) * 256 +
            BYTE_TO_UDINT(x.pRsp[2]) * 65536 + BYTE_TO_UDINT(x.pRsp[3]) * 16777216;
        nProductCode := BYTE_TO_UDINT(x.pRsp[4]) + BYTE_TO_UDINT(x.pRsp[5]) * 256 +
            BYTE_TO_UDINT(x.pRsp[6]) * 65536 + BYTE_TO_UDINT(x.pRsp[7]) * 16777216;
        nRevision := BYTE_TO_UDINT(x.pRsp[8]) + BYTE_TO_UDINT(x.pRsp[9]) * 256 +
            BYTE_TO_UDINT(x.pRsp[10]) * 65536 + BYTE_TO_UDINT(x.pRsp[11]) * 16777216;
        nSerial := BYTE_TO_UDINT(x.pRsp[12]) + BYTE_TO_UDINT(x.pRsp[13]) * 256 +
            BYTE_TO_UDINT(x.pRsp[14]) * 65536 + BYTE_TO_UDINT(x.pRsp[15]) * 16777216;
        /* ASCII fields: name@16[32], fw@48[16], hw@64[16] */
        i := 0;
        WHILE i < 32 DO
            pDeviceName[i] := x.pRsp[16 + i];
            i := i + 1;
        END_WHILE;
        i := 0;
        WHILE i < 16 DO
            pFirmware[i] := x.pRsp[48 + i];
            pHardware[i] := x.pRsp[64 + i];
            i := i + 1;
        END_WHILE;
        bDone := TRUE;
    END_IF;
    IF x.bError THEN
        bError := TRUE;
        nErrId := x.nErrId;
    END_IF;
END_FUNCTION_BLOCK
