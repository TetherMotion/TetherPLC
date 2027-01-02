// eoe_case.st — EoE e2e case: drives FB_EcEoeGetIp / FB_EcEoeTx /
// FB_EcEoeService against tplc-ec-pump's ec.eoe.* params (real
// EtherCAT mailbox to beckhoff_slave_chain).  mask AT %QD0 accumulates
// result bits; the steps file expects 7 (bits 1+2+4) at the end.
// (slave->master RX is exercised at param level in eoe_e2e.sh — the
// slave-side injection lives on the fleet IO endpoint, not reachable
// from the PLC program.)
PROGRAM eoe_case
VAR
    st : INT;
    waitN : INT;
    mask AT %QD0 : UDINT;
    exIp : BOOL;
    exTx : BOOL;
    ip : FB_EcEoeGetIp;
    tx : FB_EcEoeTx;
    bad : FB_EcEoeService;
    ok1 : BOOL;
    ok2 : BOOL;
    ok3 : BOOL;
    i : INT;
END_VAR
    IF st = 0 THEN
        mask := 0;
        waitN := 0;
        i := 0;
        WHILE i < 1518 DO
            tx.pFrame[i] := 0;
            i := i + 1;
        END_WHILE;
        /* 200-byte frame: bytes cycling 'A'..'Z' — exercises the
           two-fragment split (96B quantum + 104B tail; the 128B
           mailbox leaves 118B per fragment) */
        i := 0;
        WHILE i < 200 DO
            tx.pFrame[i] := 65 + (i MOD 26);
            i := i + 1;
        END_WHILE;
        tx.nSlaveAddr := 3;
        tx.nFrameLen := 200;
        ip.nSlaveAddr := 3;
        exIp := TRUE;
        st := 1;
    ELSIF st = 1 THEN
        IF ip.bDone OR ip.bError THEN
            ok1 := ip.bDone AND NOT ip.bError AND
                    ip.nFlags = 16#3F AND
                    ip.nIp = 3232235876 AND   // 192.168.1.100
                    ip.pMac[0] = 0 AND ip.pMac[1] = 1 AND
                    ip.pMac[5] = 5;
            IF ok1 THEN mask := mask + 1; END_IF;
            exIp := FALSE;
            exTx := TRUE;
            waitN := 0;
            st := 2;
        ELSIF waitN > 400 THEN
            st := 90;
        ELSE
            waitN := waitN + 1;
        END_IF;
    ELSIF st = 2 THEN
        IF tx.bDone OR tx.bError THEN
            ok2 := tx.bDone AND NOT tx.bError AND tx.nFrags = 2;
            IF ok2 THEN mask := mask + 2; END_IF;
            exTx := FALSE;
            bad.Execute := TRUE;
            bad.nSlaveAddr := 99;    // out of range
            bad.nCmd := 6;           // GET_IP
            bad.nPort := 0;
            bad.nReqLen := 0;
            waitN := 0;
            st := 3;
        ELSIF waitN > 400 THEN
            st := 90;
        ELSE
            waitN := waitN + 1;
        END_IF;
    ELSIF st = 3 THEN
        IF bad.bError THEN
            ok3 := bad.nErrId <> 0;
            IF ok3 THEN mask := mask + 4; END_IF;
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
    ip.Execute := exIp;
    tx.Execute := exTx;
    bad();
    ip();
    tx();
END_PROGRAM
