// aoe_case.st — AoE e2e case: drives FB_EcAoeDeviceInfo /
// FB_EcAoeWrite / FB_EcAoeRead / FB_EcAoeService against
// tplc-ec-pump's ec.aoe.* params (real EtherCAT mailbox to
// beckhoff_slave_chain).  mask AT %QD0 accumulates result bits; the
// steps file expects 15 (bits 1+2+4+8) at the end.
//
// The ADS READ/WRITE bodies contain NUL bytes, which cannot pass
// through tplc-io-cli setstr (strlen-truncated argv) — so the data
// path is exercised here at ST level where REQ is a real BYTE array.
// Param-level READ_DEVICE_INFO/READ_STATE/bad-slave live in
// aoe_e2e.sh.
PROGRAM aoe_case
VAR
    st : INT;
    waitN : INT;
    mask AT %QD0 : UDINT;
    exDev : BOOL;
    exWr : BOOL;
    exRd : BOOL;
    dev : FB_EcAoeDeviceInfo;
    wr : FB_EcAoeWrite;
    rd : FB_EcAoeRead;
    bad : FB_EcAoeService;
    pat : ARRAY[0..15] OF BYTE;
    ok1 : BOOL;
    ok2 : BOOL;
    ok3 : BOOL;
    ok4 : BOOL;
    i : UDINT;
    same : BOOL;
END_VAR
    IF st = 0 THEN
        mask := 0;
        waitN := 0;
        /* 16-byte write pattern: 'A'..'P' */
        i := 0;
        WHILE i < 16 DO
            pat[i] := UDINT_TO_BYTE(BYTE_TO_UDINT(16#41) + i);
            wr.pData[i] := UDINT_TO_BYTE(BYTE_TO_UDINT(16#41) + i);
            i := i + 1;
        END_WHILE;
        /* flat ADS address of symbol "AoE.In": group 0x100 offset 0
           (registered in beckhoff_slave_chain) */
        wr.nSlaveAddr := 3;
        wr.nIndexGroup := 256;
        wr.nIndexOffset := 0;
        wr.nDataLen := 16;
        rd.nSlaveAddr := 3;
        rd.nIndexGroup := 256;
        rd.nIndexOffset := 0;
        rd.nDataLen := 16;
        dev.nSlaveAddr := 3;
        bad.nSlaveAddr := 99;
        bad.nCmd := 1;
        bad.nReqLen := 0;
        exDev := TRUE;
        st := 1;
    ELSIF st = 1 THEN
        IF dev.bDone OR dev.bError THEN
            ok1 := dev.bDone AND NOT dev.bError AND
                    dev.nMajor = 1 AND dev.nMinor = 0;
            IF ok1 THEN mask := mask + 1; END_IF;
            exDev := FALSE;
            exWr := TRUE;
            waitN := 0;
            st := 2;
        ELSIF waitN > 400 THEN
            st := 90;
        ELSE
            waitN := waitN + 1;
        END_IF;
    ELSIF st = 2 THEN
        IF wr.bDone OR wr.bError THEN
            ok2 := wr.bDone AND NOT wr.bError AND wr.nAdsErr = 0;
            IF ok2 THEN mask := mask + 2; END_IF;
            exWr := FALSE;
            exRd := TRUE;
            waitN := 0;
            st := 3;
        ELSIF waitN > 400 THEN
            st := 90;
        ELSE
            waitN := waitN + 1;
        END_IF;
    ELSIF st = 3 THEN
        IF rd.bDone OR rd.bError THEN
            same := rd.bDone AND NOT rd.bError AND rd.nAdsErr = 0 AND
                    rd.nDataLenOut >= 16;
            i := 0;
            WHILE i < 16 DO
                IF rd.pData[i] <> pat[i] THEN same := FALSE; END_IF;
                i := i + 1;
            END_WHILE;
            ok3 := same;
            IF ok3 THEN mask := mask + 4; END_IF;
            exRd := FALSE;
            bad.Execute := TRUE;
            waitN := 0;
            st := 4;
        ELSIF waitN > 400 THEN
            st := 90;
        ELSE
            waitN := waitN + 1;
        END_IF;
    ELSIF st = 4 THEN
        IF bad.bError THEN
            ok4 := bad.nErrId <> 0;
            IF ok4 THEN mask := mask + 8; END_IF;
            bad.Execute := FALSE;
            st := 90;
        ELSIF waitN > 400 THEN
            st := 90;
        ELSE
            waitN := waitN + 1;
        END_IF;
    ELSIF st = 90 THEN
        // done; mask holds results
    END_IF
    dev.Execute := exDev;
    wr.Execute := exWr;
    rd.Execute := exRd;
    dev();
    wr();
    rd();
    bad();
END_PROGRAM
