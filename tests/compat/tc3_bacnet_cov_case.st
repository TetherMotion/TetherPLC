PROGRAM Tc3BacnetCovCase
VAR
    mask      AT %QD0   : DINT;
    st        : INT;
    settle    : INT;
    nLife     : UDINT;
    cov       : FB_BACnet_Cov;
    r         : FB_BACnet_ReadProperty;
    rpm       : FB_BACnet_ReadMultiple;
    evt       : FB_BACnet_EventQuery;
    evtSvc    : UDINT;
    evtGo     : BOOL;
END_VAR

// ABI v2 listener sequence against tests/compat/bacnet_test_peer.py:
// open an ephemeral-port listener, SubscribeCOV analogInput.1 with
// issueConfirmed + 600 s lifetime -> Simple-ACK; the peer emits one
// COV-Notification ~0.4 s later -> MSG_KIND 1 with present-value
// REAL 21.5, then a ConfirmedCOV-Notification (the DUT Simple-ACKs
// it) -> MSG_KIND 3 with REAL 22.5; Who-Has 'TETH-PLC' -> I-Have
// MSG_KIND 2; then a lifetime-0 SubscribeCOV cancels -> Simple-ACK
// again; a unicast segmented ReadProperty reassembles to REAL
// 21.5; and a ReadPropertyMultiple returns 4 results (3 values +
// 1 propertyAccessError).  bPollMsg is level-held from st=2 on so
// the rt drains one queued message per scan.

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
    // event drain only from st=12 on: queued notifications pop
    // one per scan in FIFO order
    bPollEvent := st >= 12,
    // ABI v6: register this listener as a foreign device of the
    // test peer (mini-BBMD) at st=0 with TTL 4 s; bFdPoll held
    // high drives ACK collection + TTL refresh (peer sees
    // repeated regfd) and gates Forwarded-NPDU acceptance
    bFdReg := (st = 0), sFdHost := '127.0.0.1', nFdPort := 47808,
    nFdTtl := 4, bFdPoll := (st >= 0),
    // ABI v7: arm the BBMD role from st=1 (listener is up by
    // then — the enable edge must land while LISTENING); the
    // peer registers itself as a foreign device and exercises
    // the FDT/BDT ops, then the counters are sampled at st=17
    bBbmdEn := (st >= 1), bBbmdPoll := (st >= 1),
    tTimeout := T#1S);

// the peer runs with --seg: its ReadProperty Complex-ACK arrives
// as 3 APDU segments; the service must reassemble before decode
r(bExecute := st = 6, sHost := '127.0.0.1', nPort := 47808,
  nObjType := 0, nObjInst := 1, nPropId := 85,
  bHasIdx := FALSE, nPropIdx := 0, tTimeout := T#1S);

// ABI v3: one ReadPropertyMultiple covering 4 specs — two value
// results (REAL 21.5, object-name, UNSIGNED 7) and one
// propertyAccessError for the unknown property
rpm(bExecute := st = 7, sHost := '127.0.0.1', nPort := 47808,
    nSpecN := 4,
    nS1ObjType := 0, nS1ObjInst := 1, nS1PropId := 85,
    bS1HasIdx := FALSE, nS1PropIdx := 0,
    nS2ObjType := 8, nS2ObjInst := 1234, nS2PropId := 77,
    bS2HasIdx := FALSE, nS2PropIdx := 0,
    nS3ObjType := 1, nS3ObjInst := 1, nS3PropId := 85,
    bS3HasIdx := FALSE, nS3PropIdx := 0,
    nS4ObjType := 0, nS4ObjInst := 1, nS4PropId := 9999,
    bS4HasIdx := FALSE, nS4PropIdx := 0,
    tTimeout := T#1S);

// ABI v4: one event/alarm query per st=9/10/11.  evtGo pulses
// TRUE for exactly one scan on each state entry so the shared
// FB sees a fresh EXEC rising edge per service; evtSvc selects
// 29 (GetEventInformation), 3 (GetAlarmSummary), 0
// (AcknowledgeAlarm).
evt(nService := evtSvc, sHost := '127.0.0.1', nPort := 47808,
    nProcId := 7, nObjType := 0, nObjInst := 1,
    nEventState := 2, nTod := 16#0B000000, sSource := 'OP',
    bHasCursor := FALSE, nCurType := 0, nCurInst := 0,
    bExecute := evtGo, tTimeout := T#1S);
evtGo := FALSE;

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
ELSIF st = 7 AND rpm.bDone THEN
    // ReadPropertyMultiple Complex-ACK: 4 results — REAL 21.5,
    // 'TETH-PLC', UNSIGNED 7, and a propertyAccessError
    // (class device=1, code unknownProperty=32)
    IF rpm.nStatus = 1 AND rpm.nNRes = 4 AND rpm.nErrId = 0 AND
       rpm.nROType[0] = 0 AND rpm.nROInst[0] = 1 AND
       rpm.nRPropId[0] = 85 AND rpm.nRErrClass[0] = 0 AND
       rpm.nRValueType[0] = 4 AND rpm.nRValueLen[0] = 4 AND
       rpm.pRValue[0][0] = 16#41 AND rpm.pRValue[0][1] = 16#AC AND
       rpm.pRValue[0][2] = 16#00 AND rpm.pRValue[0][3] = 16#00 AND
       rpm.nROType[1] = 8 AND rpm.nROInst[1] = 1234 AND
       rpm.nRPropId[1] = 77 AND rpm.nRValueType[1] = 7 AND
       rpm.nRValueLen[1] = 8 AND
       rpm.pRValue[1][0] = 16#54 AND rpm.pRValue[1][7] = 16#43 AND
       rpm.nROType[2] = 1 AND rpm.nROInst[2] = 1 AND
       rpm.nRPropId[2] = 85 AND rpm.nRValueType[2] = 2 AND
       rpm.nRValueLen[2] = 1 AND rpm.pRValue[2][0] = 16#07 AND
       rpm.nRPropId[3] = 9999 AND rpm.nRErrClass[3] = 1 AND
       rpm.nRErrCode[3] = 32 THEN
        mask := mask + 128;
    END_IF;
    st := 9;
    evtSvc := 29;
    evtGo := TRUE;
ELSIF st = 9 AND evt.bDone THEN
    // GetEventInformation Complex-ACK: one analogInput.1
    // offnormal summary (state 2, acked 0x80, notifyType event,
    // enable 0x20, timestamp 10:00:00, priority 5) + moreEvents
    IF evt.nStatus = 1 AND evt.nNSum = 1 AND evt.nMore = 1 AND
       evt.nErrId = 0 AND evt.nSOType[0] = 0 AND
       evt.nSOInst[0] = 1 AND evt.nSState[0] = 2 AND
       evt.nSAcked[0] = 128 AND evt.nSNotifyType[0] = 1 AND
       evt.nSEnable[0] = 32 AND evt.nSTStampCnt[0] = 1 AND
       evt.nSTStamp[0] = 16#0A000000 AND evt.nSPRioCnt[0] = 1 AND
       evt.nSPRio[0] = 5 THEN
        mask := mask + 256;
    END_IF;
    st := 10;
    evtSvc := 3;
    evtGo := TRUE;
ELSIF st = 10 AND evt.bDone THEN
    // GetAlarmSummary Complex-ACK: two flat summaries —
    // analogInput.1 offnormal/fault-free and analogOutput.1
    // fault; notify/enable absent (4294967295)
    IF evt.nStatus = 1 AND evt.nNSum = 2 AND evt.nMore = 0 AND
       evt.nErrId = 0 AND evt.nSOType[0] = 0 AND
       evt.nSOInst[0] = 1 AND evt.nSState[0] = 2 AND
       evt.nSAcked[0] = 128 AND
       evt.nSNotifyType[0] = 4294967295 AND
       evt.nSOType[1] = 1 AND evt.nSOInst[1] = 1 AND
       evt.nSState[1] = 1 AND evt.nSAcked[1] = 32 THEN
        mask := mask + 512;
    END_IF;
    st := 11;
    evtSvc := 0;
    evtGo := TRUE;
ELSIF st = 11 AND evt.bDone THEN
    // AcknowledgeAlarm -> Simple-ACK, no summaries
    IF evt.nStatus = 1 AND evt.nNSum = 0 AND evt.nErrId = 0 THEN
        mask := mask + 1024;
    END_IF;
    st := 12;
ELSIF st = 12 AND cov.nEnfKind = 4 THEN
    // UnconfirmedEventNotification: processId 77, device.1234,
    // analogInput.1, timestamp 10:00:00, class 5, priority 7,
    // changeOfValue, 'OVERLOAD', notifyType event, ackRequired,
    // normal->offnormal, eventValues = ctx2 changeOfValue raw
    IF cov.nEnfProcessId = 77 AND cov.nEnfInitiator = 33555666 AND
       cov.nEnfEventObj = 1 AND cov.nEnfTimestamp = 16#0A000000 AND
       cov.nEnfTsKind = 0 AND cov.nEnfNotifyClass = 5 AND
       cov.nEnfPriority = 7 AND cov.nEnfEventType = 2 AND
       cov.nEnfNotifyType = 1 AND cov.nEnfFlags = 15 AND
       cov.nEnfFromState = 0 AND cov.nEnfToState = 2 AND
       cov.sEnfMsgText = 'OVERLOAD' AND cov.nEnfValTag = 2 AND
       cov.nEnfValLen = 12 AND cov.nEnfVal[0] = 16#2E AND
       cov.nEnfVal[1] = 16#0E AND cov.nEnfVal[2] = 16#1C AND
       cov.nEnfVal[3] = 16#41 AND cov.nEnfVal[4] = 16#AC AND
       cov.nEnfVal[5] = 16#00 AND cov.nEnfVal[6] = 16#00 AND
       cov.nEnfVal[7] = 16#0F AND cov.nEnfVal[8] = 16#1A AND
       cov.nEnfVal[9] = 16#04 AND cov.nEnfVal[10] = 16#80 AND
       cov.nEnfVal[11] = 16#2F THEN
        mask := mask + 2048;
    END_IF;
    st := 13;
ELSIF st = 13 AND cov.nEnfKind = 5 THEN
    // ConfirmedEventNotification: identical parameters, kind 5 —
    // the peer verified the DUT's Simple-ACK on the wire
    IF cov.nEnfProcessId = 77 AND cov.nEnfInitiator = 33555666 AND
       cov.nEnfEventObj = 1 AND cov.nEnfTimestamp = 16#0A000000 AND
       cov.nEnfTsKind = 0 AND cov.nEnfNotifyClass = 5 AND
       cov.nEnfPriority = 7 AND cov.nEnfEventType = 2 AND
       cov.nEnfNotifyType = 1 AND cov.nEnfFlags = 15 AND
       cov.nEnfFromState = 0 AND cov.nEnfToState = 2 AND
       cov.sEnfMsgText = 'OVERLOAD' AND cov.nEnfValTag = 2 AND
       cov.nEnfValLen = 12 THEN
        mask := mask + 4096;
    END_IF;
    st := 14;
ELSIF st = 14 AND cov.nEnfKind = 4 AND cov.nEnfProcessId = 87 THEN
    // Forwarded-NPDU (BVLL func 4) unconfirmed EventNotification —
    // the BBMD wrapped it; proc 87 / 'FD-UNC' / class 8 mark it
    IF cov.nEnfNotifyClass = 8 AND cov.sEnfMsgText = 'FD-UNC' AND
       cov.nEnfValLen = 12 THEN
        mask := mask + 8192;
    END_IF;
    st := 15;
ELSIF st = 15 AND cov.nEnfKind = 5 AND cov.nEnfProcessId = 88 THEN
    // Forwarded confirmed EventNotification: Simple-ACK went to
    // the embedded bvlciAddress — peer logged a second evtconfack
    IF cov.nEnfNotifyClass = 9 AND cov.sEnfMsgText = 'FD-FWD' AND
       cov.nEnfValLen = 12 THEN
        mask := mask + 16384;
    END_IF;
    st := 16;
ELSIF st = 16 AND cov.nFdState = 2 THEN
    // FD registration: state OK, configured echo, last BVLL
    // Result code 0x0000 (success — 0x0030 is the NAK); peer
    // saw repeated regfd (TTL refresh)
    IF cov.nFdTtlEcho = 4 AND cov.nFdBbmdPort = 47808 AND
       cov.nFdLastCode = 0 THEN
        mask := mask + 32768;
    END_IF;
    st := 17;
ELSIF st = 17 AND cov.bBbmdOn AND cov.nBbmdNfd >= 1 AND
          cov.nBbmdNbdt >= 1 AND cov.nBbmdNfwd >= 1 AND
          cov.nBbmdNreg >= 1 AND cov.nBbmdLastCode = 0 THEN
    // BBMD role: peer registered (FDT=1), wrote+read a BDT
    // entry (BDT=1), its Distribute-Broadcast fanned out one
    // Forwarded-NPDU to the BDT peer (NFWD>=1), two Register-FD
    // accepts counted, last Result code OK
    mask := mask + 65536;
    st := 18;
END_IF;

END_PROGRAM
