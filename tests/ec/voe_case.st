// voe_case.st — VoE e2e case: drives FB_EcVoeEcho / FB_EcVoeDeviceInfo
// / FB_EcVoeTransact against tplc-ec-pump's ec.voe.* params (real
// EtherCAT mailbox to beckhoff_slave_chain).  mask AT %QD0 accumulates
// result bits; the steps file expects 7 (bits 1+2+4) at the end.
PROGRAM voe_case
VAR
    st : INT;
    waitN : INT;
    mask AT %QD0 : UDINT;
    exEcho : BOOL;
    exInfo : BOOL;
    echo : FB_EcVoeEcho;
    info : FB_EcVoeDeviceInfo;
    bad : FB_EcVoeTransact;
    ok1 : BOOL;
    ok2 : BOOL;
    ok3 : BOOL;
END_VAR
    IF st = 0 THEN
        mask := 0;
        waitN := 0;
        echo.pReq[0] := 72;    // 'H'
        echo.pReq[1] := 73;    // 'I'
        echo.nSlaveAddr := 3;
        echo.nReqLen := 2;
        exEcho := TRUE;
        st := 1;
    ELSIF st = 1 THEN
        IF echo.bDone OR echo.bError THEN
            ok1 := echo.bDone AND NOT echo.bError AND
                    echo.nRspLen = 2 AND
                    echo.pRsp[0] = 72 AND echo.pRsp[1] = 73;
            IF ok1 THEN mask := mask + 1; END_IF;
            exEcho := FALSE;
            info.nSlaveAddr := 3;
            exInfo := TRUE;
            waitN := 0;
            st := 2;
        ELSIF waitN > 200 THEN
            st := 90;
        ELSE
            waitN := waitN + 1;
        END_IF;
    ELSIF st = 2 THEN
        IF info.bDone OR info.bError THEN
            ok2 := info.bDone AND NOT info.bError AND
                    info.nProductCode = 16#12345678 AND
                    info.nRevision = 16#00010002 AND
                    info.pDeviceName[0] = 69 AND   // 'E'
                    info.pDeviceName[1] = 116 AND  // 't'
                    info.pDeviceName[2] = 104;     // 'h'
            IF ok2 THEN mask := mask + 2; END_IF;
            exInfo := FALSE;
            bad.Execute := TRUE;
            bad.nSlaveAddr := 99;    // out of range
            bad.nVendorType := 1;
            bad.nReqLen := 0;
            waitN := 0;
            st := 3;
        ELSIF waitN > 200 THEN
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
        ELSIF waitN > 200 THEN
            st := 90;
        ELSE
            waitN := waitN + 1;
        END_IF;
    ELSIF st = 90 THEN
        // done; mask holds results
    END_IF
    echo.Execute := exEcho;
    info.Execute := exInfo;
    bad();
    echo();
    info();
END_PROGRAM
