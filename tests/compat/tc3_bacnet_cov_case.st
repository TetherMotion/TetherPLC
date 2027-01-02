PROGRAM Tc3BacnetCovCase
VAR
    mask      AT %QD0   : DINT;
    st        : INT;
    settle    : INT;
    nLife     : UDINT;
    cov       : FB_BACnet_Cov;
    r         : FB_BACnet_ReadProperty;
END_VAR

// ABI v2 listener sequence against tests/compat/bacnet_test_peer.py:
// open an ephemeral-port listener, SubscribeCOV analogInput.1 with
// issueConfirmed + 600 s lifetime -> Simple-ACK; the peer emits one
// COV-Notification ~0.4 s later -> MSG_KIND 1 with present-value
// REAL 21.5, then a ConfirmedCOV-Notification (the DUT Simple-ACKs
// it) -> MSG_KIND 3 with REAL 22.5; Who-Has 'TETH-PLC' -> I-Have
// MSG_KIND 2; then a lifetime-0 SubscribeCOV cancels -> Simple-ACK
// again.  bPollMsg is level-held from st=2 on so the rt drains one
// queued message per scan.

nLife := 600;
IF st = 5 THEN
    nLife := 0;
END_IF;

cov(nPort := 0, nPeerPort := 47808,
    bListen := st = 0, bUnlisten := FALSE,
    sPeer := '127.0.0.1',
    nObjType := 0, nObjInst := 1,
    nLifetime := nLife, bIssueConfirmed := TRUE,
    bSubscribe := (st = 1) OR (st = 5),
    nSearch := 'TETH-PLC', nRangeLo := 0, nRangeHi := 0,
    bWhoHas := st = 3,
    bPollMsg := st >= 2,
    tTimeout := T#1S);

// the peer runs with --seg: its ReadProperty Complex-ACK arrives
// as 3 APDU segments; the service must reassemble before decode
r(bExecute := st = 6, sHost := '127.0.0.1', nPort := 47808,
  nObjType := 0, nObjInst := 1, nPropId := 85,
  bHasIdx := FALSE, nPropIdx := 0, tTimeout := T#1S);

IF st = 0 AND cov.bListening THEN
    IF cov.hListener <> 0 AND cov.nErrId = 0 THEN
        mask := mask + 1;
    END_IF;
    st := 1;
ELSIF st = 1 AND cov.bSubDone THEN
    IF cov.nSubStatus = 1 AND cov.hSubscription <> 0 AND
       cov.nErrId = 0 THEN
        mask := mask + 2;
    END_IF;
    st := 2;
ELSIF st = 2 AND cov.nMsgKind = 1 THEN
    // COV-Notification: monitored analogInput.1, one value
    // present-value(85) REAL 21.5 = 41 AC 00 00
    IF cov.nMsgNVals >= 1 AND cov.nMsgMonitored = 1 AND
       cov.nMsgValProp[0] = 85 AND cov.nMsgValIdx[0] = 4294967295 AND
       cov.nMsgValType[0] = 4 AND cov.nMsgValLen[0] = 4 AND
       cov.nMsgVal[0][0] = 16#41 AND cov.nMsgVal[0][1] = 16#AC AND
       cov.nMsgVal[0][2] = 16#00 AND cov.nMsgVal[0][3] = 16#00 AND
       cov.nMsgProcessId <> 0 THEN
        mask := mask + 4;
    END_IF;
    st := 8;
ELSIF st = 8 AND cov.nMsgKind = 3 THEN
    // ConfirmedCOV-Notification: same monitored analogInput.1,
    // present-value(85) REAL 22.5 = 41 B4 00 00
    IF cov.nMsgNVals >= 1 AND cov.nMsgMonitored = 1 AND
       cov.nMsgValProp[0] = 85 AND cov.nMsgValIdx[0] = 4294967295 AND
       cov.nMsgValType[0] = 4 AND cov.nMsgValLen[0] = 4 AND
       cov.nMsgVal[0][0] = 16#41 AND cov.nMsgVal[0][1] = 16#B4 AND
       cov.nMsgVal[0][2] = 16#00 AND cov.nMsgVal[0][3] = 16#00 THEN
        mask := mask + 32;
    END_IF;
    st := 3;
    settle := 0;
ELSIF st = 3 THEN
    settle := settle + 1;
    IF settle > 60 THEN
        st := 4;
    END_IF;
ELSIF st = 4 AND cov.nMsgKind = 2 THEN
    // I-Have: device(8).1234 identifier, analogInput.1 object,
    // objectName 'TETH-PLC'
    IF cov.nMsgInitiator = 33555666 AND cov.nMsgMonitored = 1 AND
       cov.sMsgName = 'TETH-PLC' AND cov.nMsgNVals = 0 THEN
        mask := mask + 8;
    END_IF;
    st := 5;
ELSIF st = 5 AND cov.bSubDone THEN
    // cancel subscription (lifetime 0) -> Simple-ACK again
    IF cov.nSubStatus = 1 AND cov.nErrId = 0 THEN
        mask := mask + 16;
    END_IF;
    st := 6;
ELSIF st = 6 AND r.bDone THEN
    // segmented Complex-ACK reassembled into REAL 21.5
    IF r.nStatus = 1 AND r.nService = 12 AND r.nValueType = 4 AND
       r.nValueLen = 4 AND r.pValue[0] = 16#41 AND
       r.pValue[1] = 16#AC AND r.pValue[2] = 16#00 AND
       r.pValue[3] = 16#00 AND r.nRObjType = 0 AND
       r.nRObjInst = 1 AND r.nRPropId = 85 AND r.nErrId = 0 THEN
        mask := mask + 64;
    END_IF;
    st := 7;
END_IF;

END_PROGRAM
