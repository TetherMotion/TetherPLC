// Tc3_sACN -> Tc3_BACnetRev14 BACnet/IP client wrappers.
// Beckhoff's BACnet integration is device-configuration-driven
// (FBs are generated per configured device in TwinCAT), so there
// is no static TwinCAT FB API to mirror; these wrappers expose
// the tplc-bacnet service (ASHRAE 135 over UDP 47808) as
// poll-driven function blocks in the same shape as the other
// compat libraries.
// Differences from a TwinCAT BACnet device binding, documented in
// docs/plc/compat/README.md:
//   - Who-Is/ReadProperty/WriteProperty plus ABI v2 listener
//     services: persistent UDP listener, SubscribeCOV with
//     Simple-ACK polling, COV notifications (unconfirmed and
//     confirmed) and I-Have replies drained as messages, and
//     Who-Has requests. ABI v3 adds ReadPropertyMultiple; ABI v4
//     adds the GetAlarmSummary/GetEventInformation/
//     AcknowledgeAlarm query services. Segmented Complex-ACK
//     responses are reassembled; request-side segmentation is
//     not implemented.
//   - Values cross as raw BACnet application-tag payload bytes:
//     nValueType selects the tag (1=boolean, 2=unsigned, 3=integer,
//     4=real, 5=double, 6=octetString, 7=characterString,
//     9=enumerated, 12=objectIdentifier) and pValue holds the tag
//     payload in wire byte order.
//   - nErrId carries tplc-bacnet service/transport codes.
// Sources: docs/plc/plan/21-twincat-libraries.md §7 (TF8020).

FUNCTION_BLOCK FB_BACnet_WhoIs
VAR_INPUT
    sHost : STRING[15];        // "" or "255.255.255.255" = broadcast
    nPort : UDINT := 47808;
    bHasRange : BOOL;
    nRangeLo : UDINT;
    nRangeHi : UDINT;
    bExecute : BOOL;
    tTimeout : TIME := T#1S;
END_VAR
VAR_OUTPUT
    bBusy : BOOL;
    bDone : BOOL;
    bError : BOOL;
    nErrId : UDINT;
    nStatus : DINT;
    nDevCount : UDINT;
    nDevId : ARRAY[0..7] OF UDINT;   // (objType<<22)|instance
    nDevIp : ARRAY[0..31] OF BYTE;   // 4 bytes per device
    nDevVendor : UDINT;
    nDevMaxApdu : UDINT;
    nDevSeg : UDINT;
END_VAR
VAR
    bac : FB_Bacnet;
    i : UDINT;
END_VAR
    bac.FUNC := 1;
    bac.HOST := sHost;
    bac.PORT := nPort;
    bac.HAS_RANGE := bHasRange;
    bac.RANGE_LO := nRangeLo;
    bac.RANGE_HI := nRangeHi;
    bac.TIMEOUT := tTimeout;
    bac.EXEC := bExecute;
    bac();
    bBusy := bac.BUSY;
    bDone := bac.DONE;
    nStatus := bac.STATUS;
    nErrId := bac.ERRID;
    nDevCount := bac.DEV_COUNT;
    nDevVendor := bac.DEV_VENDOR;
    nDevMaxApdu := bac.DEV_MAX_APDU;
    nDevSeg := bac.DEV_SEG;
    IF bac.DONE THEN
        i := 0;
        WHILE i < bac.DEV_COUNT AND i < 8 DO
            nDevId[i] := bac.DEV_ID[i];
            nDevIp[i*4] := bac.DEV_IP[i*4];
            nDevIp[i*4+1] := bac.DEV_IP[i*4+1];
            nDevIp[i*4+2] := bac.DEV_IP[i*4+2];
            nDevIp[i*4+3] := bac.DEV_IP[i*4+3];
            i := i + 1;
        END_WHILE;
    END_IF;
    bError := (bac.ERRID <> 0) OR (bac.STATUS >= 2);
END_FUNCTION_BLOCK

FUNCTION_BLOCK FB_BACnet_ReadProperty
VAR_INPUT
    sHost : STRING[15];
    nPort : UDINT := 47808;
    nObjType : UDINT;          // e.g. 8=device, 0=analogInput
    nObjInst : UDINT;
    nPropId : UDINT;           // e.g. 85=present-value, 77=object-name
    bHasIdx : BOOL;
    nPropIdx : UDINT;          // array index when bHasIdx
    bExecute : BOOL;
    tTimeout : TIME := T#1S;
END_VAR
VAR_OUTPUT
    bBusy : BOOL;
    bDone : BOOL;
    bError : BOOL;
    nErrId : UDINT;
    nStatus : DINT;
    nService : UDINT;
    nApdu : UDINT;
    nRObjType : UDINT;
    nRObjInst : UDINT;
    nRPropId : UDINT;
    nValueType : UDINT;        // app tag of returned value
    nValueLen : UDINT;
    pValue : ARRAY[0..255] OF BYTE;
END_VAR
VAR
    bac : FB_Bacnet;
    i : UDINT;
END_VAR
    bac.FUNC := 2;
    bac.HOST := sHost;
    bac.PORT := nPort;
    bac.OBJ_TYPE := nObjType;
    bac.OBJ_INST := nObjInst;
    bac.PROP_ID := nPropId;
    bac.HAS_IDX := bHasIdx;
    bac.PROP_IDX := nPropIdx;
    bac.TIMEOUT := tTimeout;
    bac.EXEC := bExecute;
    bac();
    bBusy := bac.BUSY;
    bDone := bac.DONE;
    nStatus := bac.STATUS;
    nErrId := bac.ERRID;
    nService := bac.R_SERVICE;
    nApdu := bac.R_APDU;
    nRObjType := bac.R_OBJ_TYPE;
    nRObjInst := bac.R_OBJ_INST;
    nRPropId := bac.R_PROP_ID;
    nValueType := bac.R_VTYPE;
    nValueLen := bac.R_VLEN;
    IF bac.DONE THEN
        i := 0;
        WHILE i < bac.R_VLEN AND i < 256 DO
            pValue[i] := bac.R_VAL[i];
            i := i + 1;
        END_WHILE;
    END_IF;
    bError := (bac.ERRID <> 0) OR (bac.STATUS >= 2);
END_FUNCTION_BLOCK

FUNCTION_BLOCK FB_BACnet_WriteProperty
VAR_INPUT
    sHost : STRING[15];
    nPort : UDINT := 47808;
    nObjType : UDINT;
    nObjInst : UDINT;
    nPropId : UDINT;
    bHasIdx : BOOL;
    nPropIdx : UDINT;
    nValueType : UDINT;        // app tag for the value
    nValueLen : UDINT;
    pValue : ARRAY[0..255] OF BYTE;
    bHasPrio : BOOL;
    nPriority : UDINT;         // 1..16 when bHasPrio
    bExecute : BOOL;
    tTimeout : TIME := T#1S;
END_VAR
VAR_OUTPUT
    bBusy : BOOL;
    bDone : BOOL;
    bError : BOOL;
    nErrId : UDINT;
    nStatus : DINT;
    nService : UDINT;
END_VAR
VAR
    bac : FB_Bacnet;
    i : UDINT;
END_VAR
    bac.FUNC := 3;
    bac.HOST := sHost;
    bac.PORT := nPort;
    bac.OBJ_TYPE := nObjType;
    bac.OBJ_INST := nObjInst;
    bac.PROP_ID := nPropId;
    bac.HAS_IDX := bHasIdx;
    bac.PROP_IDX := nPropIdx;
    bac.VAL_TYPE := nValueType;
    bac.VLEN := nValueLen;
    i := 0;
    WHILE i < nValueLen AND i < 256 DO
        bac.VAL[i] := pValue[i];
        i := i + 1;
    END_WHILE;
    bac.HAS_PRIO := bHasPrio;
    bac.PRIORITY := nPriority;
    bac.TIMEOUT := tTimeout;
    bac.EXEC := bExecute;
    bac();
    bBusy := bac.BUSY;
    bDone := bac.DONE;
    nStatus := bac.STATUS;
    nErrId := bac.ERRID;
    nService := bac.R_SERVICE;
    bError := (bac.ERRID <> 0) OR (bac.STATUS >= 2);
END_FUNCTION_BLOCK

// ---- ABI v2 listener wrappers ----
// Each wrapper owns one FB_Bacnet instance; the listener socket,
// subscriptions, and message queue live inside that instance, so
// callers that want notifications to land on the same socket as a
// subscription must drive both from ONE FB_Bacnet_Cov instance.

FUNCTION_BLOCK FB_BACnet_Listener
VAR_INPUT
    nPort : UDINT := 0;          // 0 = ephemeral port
    bListen : BOOL;              // rising edge opens the socket
    bUnlisten : BOOL;            // rising edge closes it
END_VAR
VAR_OUTPUT
    bListening : BOOL;
    hListener : UDINT;
    nErrId : UDINT;
END_VAR
VAR
    bac : FB_Bacnet;
END_VAR
    bac.LPORT := nPort;
    bac.LISTEN := bListen;
    bac.UNLISTEN := bUnlisten;
    bac();
    bListening := bac.LISTENING;
    hListener := bac.LHANDLE;
    nErrId := bac.ERRID;
END_FUNCTION_BLOCK

FUNCTION_BLOCK FB_BACnet_SubscribeCOV
VAR_INPUT
    sHost : STRING[15];          // subscribing device address
    nPort : UDINT := 47808;
    nObjType : UDINT;            // monitored object type
    nObjInst : UDINT;
    nLifetime : UDINT;           // seconds; 0 = cancel subscription
    bIssueConfirmed : BOOL;      // request confirmed notifications
    tTimeout : TIME := T#1S;
    bExecute : BOOL;             // rising edge sends SubscribeCOV
    // NOTE: this wrapper owns a private FB_Bacnet instance, so its
    // listener is separate — notifications for this subscription
    // land on THIS instance's socket and are only reachable via
    // FB_BACnet_Cov.  Use FB_BACnet_Cov for combined use.
END_VAR
VAR_OUTPUT
    bBusy : BOOL;
    bDone : BOOL;
    nStatus : DINT;              // 1 = Simple-ACK received
    nErrId : UDINT;
    hSubscription : UDINT;
END_VAR
VAR
    bac : FB_Bacnet;
END_VAR
    bac.HOST := sHost;
    bac.PORT := nPort;
    bac.OBJ_TYPE := nObjType;
    bac.OBJ_INST := nObjInst;
    bac.COV_LIFE := nLifetime;
    bac.COV_CONF := bIssueConfirmed;
    bac.TIMEOUT := tTimeout;
    bac.COV_SUB := bExecute;
    bac();
    bBusy := bac.SUB_BUSY;
    bDone := bac.SUB_DONE;
    nStatus := bac.SUB_STATUS;
    nErrId := bac.ERRID;
    hSubscription := bac.SUB_HANDLE;
END_FUNCTION_BLOCK

FUNCTION_BLOCK FB_BACnet_Cov
// Combined listener + subscription + notification drain on ONE
// FB_Bacnet instance: open the listener, subscribe to a monitored
// object, send Who-Has, and poll queued COV-Notification / I-Have
// / EventNotification messages.  sPeer/nPeerPort address BOTH the
// subscribe target and
// the Who-Has destination — use separate instances for different
// peers.
VAR_INPUT
    nPort : UDINT := 0;           // listener UDP port; 0 = ephemeral
    bListen : BOOL;               // rising edge opens the socket
    bUnlisten : BOOL;             // rising edge closes it
    // SubscribeCOV request fields (sent on bSubscribe edge)
    sPeer : STRING[15];           // subscribing device / broadcast
    nPeerPort : UDINT := 47808;
    nObjType : UDINT;             // monitored object type
    nObjInst : UDINT;
    nLifetime : UDINT;            // seconds; 0 = cancel subscription
    bIssueConfirmed : BOOL;
    bSubscribe : BOOL;
    // Who-Has request fields (sent on bWhoHas edge):
    nSearch : STRING[63];         // objectName search; "" = all
    nRangeLo : UDINT := 0;
    nRangeHi : UDINT := 0;        // 0/0 = no device bound
    bWhoHas : BOOL;
    // message drain: one queued message per bPollMsg rising edge
    bPollMsg : BOOL;
    // event-notification drain (ABI v5): one queued
    // EventNotification per bPollEvent level-held scan — same
    // listener, independent FIFO from the COV queue
    bPollEvent : BOOL;
    // Foreign-Device registration (ABI v6): bFdReg rising edge
    // registers this listener with the BBMD at sFdHost:nFdPort
    // for nFdTtl seconds (0 = unregister); hold bFdPoll high so
    // the registration ACK is collected and refreshes go out —
    // Forwarded-NPDU traffic is only accepted while registered
    bFdReg : BOOL;
    sFdHost : STRING[15];
    nFdPort : UDINT := 47808;
    nFdTtl : UDINT := 60;
    bFdPoll : BOOL;
    // BBMD role (ABI v7): bBbmdEn rising edge arms/disarms the
    // broadcast-management server side of this listener — while
    // enabled it answers Register-FD/BDT/FDT requests and fans
    // broadcast NPDUs out to registered foreign devices.  Hold
    // bBbmdPoll high to mirror the status counters each scan.
    bBbmdEn : BOOL;
    bBbmdPoll : BOOL;
    tTimeout : TIME := T#1S;
END_VAR
VAR_OUTPUT
    bListening : BOOL;
    hListener : UDINT;
    nErrId : UDINT;
    // subscription status
    bSubBusy : BOOL;
    bSubDone : BOOL;
    nSubStatus : DINT;
    hSubscription : UDINT;
    // drained message: bMsgNew is TRUE while MSG_KIND <> 0, i.e.
    // after a successful poll until the next empty poll clears it
    // (the rt leaves MSG_* untouched on an empty queue, so clear
    // nMsgKind manually or treat bMsgNew as "last poll got one")
    bMsgNew : BOOL;
    nMsgKind : UDINT;             // 1=COV-Notification 2=I-Have
                                  // 3=ConfirmedCOV-Notification
    nMsgProcessId : UDINT;
    nMsgInitiator : UDINT;        // packed (type<<22)|inst
    nMsgMonitored : UDINT;        // packed object id
    nMsgTimeRemaining : UDINT;
    nMsgPeer : UDINT;             // sender IPv4 (network byte order)
    nMsgNVals : UDINT;
    sMsgName : STRING[63];        // I-Have object name
    nMsgValProp : ARRAY[0..7] OF UDINT;
    nMsgValIdx : ARRAY[0..7] OF UDINT;   // 4294967295 = absent
    nMsgValType : ARRAY[0..7] OF UDINT;  // app tag number
    nMsgValLen : ARRAY[0..7] OF UDINT;
    nMsgVal : ARRAY[0..7] OF ARRAY[0..63] OF BYTE;
    // drained EventNotification: bEnfNew is TRUE while
    // nEnfKind <> 0 (4=Unconfirmed 5=Confirmed); eventValues is
    // passed through raw — nEnfValTag is the NotificationParameters
    // alternative number, nEnfVal the encoded element bytes
    bEnfNew : BOOL;
    nEnfKind : UDINT;
    nEnfProcessId : UDINT;
    nEnfInitiator : UDINT;        // packed (type<<22)|inst
    nEnfEventObj : UDINT;         // packed objectIdentifier
    nEnfTimestamp : UDINT;        // hh<<24|mm<<16|ss<<8|cs for
                                  // 'time', sequence number else
    nEnfTsKind : UDINT;           // 0=time 1=sequence 2=datetime
    nEnfNotifyClass : UDINT;
    nEnfPriority : UDINT;
    nEnfEventType : UDINT;        // EventType enumerated
    nEnfNotifyType : UDINT;       // NotifyType enumerated
    nEnfFromState : UDINT;        // 4294967295 = absent
    nEnfToState : UDINT;
    nEnfFlags : UDINT;            // bit0 msgText bit1 ackReq
                                  // bit2 fromState bit3 values
    sEnfMsgText : STRING[63];
    nEnfValTag : UDINT;           // 4294967295 = absent
    nEnfValLen : UDINT;
    nEnfVal : ARRAY[0..127] OF BYTE;
    // Foreign-Device status (ABI v6): nFdState 0=none 1=pending
    // 2=registered 3=error/retrying; nFdRenew = ms until the next
    // refresh while registered; nFdLastCode = last BVLL Result
    nFdState : UDINT;
    nFdBbmdIp : UDINT;            // configured BBMD IPv4
    nFdBbmdPort : UDINT;
    nFdTtlEcho : UDINT;           // configured TTL echo
    nFdRenew : UDINT;
    nFdLastCode : UDINT;
    // BBMD role status (ABI v7): bBbmdOn mirrors the enabled
    // flag; counters reflect the FDT/BDT tables and cumulative
    // forwarded-NPDU / Register-FD totals; nBbmdLastCode = last
    // BVLL Result code sent to a foreign device
    bBbmdOn : BOOL;
    nBbmdNfd : UDINT;             // live FDT entries
    nBbmdNbdt : UDINT;            // live BDT entries
    nBbmdNfwd : UDINT;            // Forwarded-NPDUs emitted
    nBbmdNreg : UDINT;            // Register-FD requests seen
    nBbmdLastCode : UDINT;
END_VAR
VAR
    bac : FB_Bacnet;
    i : UDINT;
END_VAR
    bac.LPORT := nPort;
    bac.LISTEN := bListen;
    bac.UNLISTEN := bUnlisten;
    bac.HOST := sPeer;
    bac.PORT := nPeerPort;
    bac.OBJ_TYPE := nObjType;
    bac.OBJ_INST := nObjInst;
    bac.COV_LIFE := nLifetime;
    bac.COV_CONF := bIssueConfirmed;
    bac.TIMEOUT := tTimeout;
    bac.COV_SUB := bSubscribe;
    bac.WHONAME := nSearch;
    bac.RANGE_LO := nRangeLo;
    bac.RANGE_HI := nRangeHi;
    bac.WHOHAS := bWhoHas;
    bac.COVPOLL := bPollMsg;
    bac.ENF_POLL := bPollEvent;
    bac.FD_REG := bFdReg;
    bac.FD_TTL := nFdTtl;
    bac.FD_HOST := sFdHost;
    bac.FD_PORT := nFdPort;
    bac.FD_POLL := bFdPoll;
    bac.BBMD_EN := bBbmdEn;
    bac.BBMD_POLL := bBbmdPoll;
    bac();
    bListening := bac.LISTENING;
    hListener := bac.LHANDLE;
    nErrId := bac.ERRID;
    bSubBusy := bac.SUB_BUSY;
    bSubDone := bac.SUB_DONE;
    nSubStatus := bac.SUB_STATUS;
    hSubscription := bac.SUB_HANDLE;
    nMsgKind := bac.MSG_KIND;
    nMsgProcessId := bac.MSG_PROC;
    nMsgInitiator := bac.MSG_INIT;
    nMsgMonitored := bac.MSG_MON;
    nMsgTimeRemaining := bac.MSG_TREM;
    nMsgPeer := bac.MSG_PEER;
    nMsgNVals := bac.MSG_NVALS;
    sMsgName := bac.MSG_NAME;
    i := 0;
    WHILE i < 8 DO
        nMsgValProp[i] := bac.MSG_VPROP[i];
        nMsgValIdx[i] := bac.MSG_VIDX[i];
        nMsgValType[i] := bac.MSG_VTYPE[i];
        nMsgValLen[i] := bac.MSG_VLEN[i];
        nMsgVal[i] := bac.MSG_VVAL[i];
        i := i + 1;
    END_WHILE;
    bMsgNew := (bac.MSG_KIND <> 0);
    bEnfNew := (bac.ENF_KIND <> 0);
    nEnfKind := bac.ENF_KIND;
    nEnfProcessId := bac.ENF_PROC;
    nEnfInitiator := bac.ENF_INIT;
    nEnfEventObj := bac.ENF_EOBJ;
    nEnfTimestamp := bac.ENF_TSTAMP;
    nEnfTsKind := bac.ENF_TSKIND;
    nEnfNotifyClass := bac.ENF_NCLASS;
    nEnfPriority := bac.ENF_PRIO;
    nEnfEventType := bac.ENF_ETYPE;
    nEnfNotifyType := bac.ENF_NTYPE;
    nEnfFromState := bac.ENF_FSTATE;
    nEnfToState := bac.ENF_TOSTATE;
    nEnfFlags := bac.ENF_FLAGS;
    sEnfMsgText := bac.ENF_MTEXT;
    nEnfValTag := bac.ENF_VTAG;
    nEnfValLen := bac.ENF_VLEN;
    nEnfVal := bac.ENF_VAL;
    nFdState := bac.FD_STATE;
    nFdBbmdIp := bac.FD_BBIP;
    nFdBbmdPort := bac.FD_BPORT;
    nFdTtlEcho := bac.FD_RTTL;
    nFdRenew := bac.FD_RENEW;
    nFdLastCode := bac.FD_LCODE;
    bBbmdOn := (bac.BBMD_ENABLED <> 0);
    nBbmdNfd := bac.BBMD_NFD;
    nBbmdNbdt := bac.BBMD_NBDT;
    nBbmdNfwd := bac.BBMD_NFWD;
    nBbmdNreg := bac.BBMD_NREG;
    nBbmdLastCode := bac.BBMD_LCODE;
END_FUNCTION_BLOCK

// ---- ABI v3 ReadPropertyMultiple wrapper ----
// One confirmed ReadPropertyMultiple (service 14) per bExecute
// rising edge: up to 4 specs (object + single propertyReference
// each), up to 8 decoded results.  nSpecN is the number of specs
// sent (1..4); results for specs beyond nSpecN are ignored by the
// service but may still appear in the ACK.
FUNCTION_BLOCK FB_BACnet_ReadMultiple
VAR_INPUT
    sHost : STRING[15];
    nPort : UDINT := 47808;
    nSpecN : UDINT := 1;         // number of specs (1..4)
    // spec 1..4: object + propertyReference each
    nS1ObjType : UDINT;  nS1ObjInst : UDINT;
    nS1PropId : UDINT;   bS1HasIdx : BOOL;  nS1PropIdx : UDINT;
    nS2ObjType : UDINT;  nS2ObjInst : UDINT;
    nS2PropId : UDINT;   bS2HasIdx : BOOL;  nS2PropIdx : UDINT;
    nS3ObjType : UDINT;  nS3ObjInst : UDINT;
    nS3PropId : UDINT;   bS3HasIdx : BOOL;  nS3PropIdx : UDINT;
    nS4ObjType : UDINT;  nS4ObjInst : UDINT;
    nS4PropId : UDINT;   bS4HasIdx : BOOL;  nS4PropIdx : UDINT;
    bExecute : BOOL;
    tTimeout : TIME := T#1S;
END_VAR
VAR_OUTPUT
    bBusy : BOOL;
    bDone : BOOL;
    bError : BOOL;
    nErrId : UDINT;
    nStatus : DINT;
    nNRes : UDINT;              // results decoded in the ACK
    nROType : ARRAY[0..7] OF UDINT;
    nROInst : ARRAY[0..7] OF UDINT;
    nRPropId : ARRAY[0..7] OF UDINT;
    nRPropIdx : ARRAY[0..7] OF UDINT;  // 4294967295 = absent
    nRErrClass : ARRAY[0..7] OF UDINT; // nonzero = propertyAccessError
    nRErrCode : ARRAY[0..7] OF UDINT;
    nRValueType : ARRAY[0..7] OF UDINT; // app tag of returned value
    nRValueLen : ARRAY[0..7] OF UDINT;
    pRValue : ARRAY[0..7] OF ARRAY[0..63] OF BYTE;
END_VAR
VAR
    bac : FB_Bacnet;
    i : UDINT;
END_VAR
    bac.HOST := sHost;
    bac.PORT := nPort;
    bac.RPM_N := nSpecN;
    bac.RPM_OBJ_TYPE[0] := nS1ObjType;
    bac.RPM_OBJ_INST[0] := nS1ObjInst;
    bac.RPM_PROP_ID[0] := nS1PropId;
    bac.RPM_HAS_IDX[0] := BOOL_TO_UDINT(bS1HasIdx);
    bac.RPM_PROP_IDX[0] := nS1PropIdx;
    bac.RPM_OBJ_TYPE[1] := nS2ObjType;
    bac.RPM_OBJ_INST[1] := nS2ObjInst;
    bac.RPM_PROP_ID[1] := nS2PropId;
    bac.RPM_HAS_IDX[1] := BOOL_TO_UDINT(bS2HasIdx);
    bac.RPM_PROP_IDX[1] := nS2PropIdx;
    bac.RPM_OBJ_TYPE[2] := nS3ObjType;
    bac.RPM_OBJ_INST[2] := nS3ObjInst;
    bac.RPM_PROP_ID[2] := nS3PropId;
    bac.RPM_HAS_IDX[2] := BOOL_TO_UDINT(bS3HasIdx);
    bac.RPM_PROP_IDX[2] := nS3PropIdx;
    bac.RPM_OBJ_TYPE[3] := nS4ObjType;
    bac.RPM_OBJ_INST[3] := nS4ObjInst;
    bac.RPM_PROP_ID[3] := nS4PropId;
    bac.RPM_HAS_IDX[3] := BOOL_TO_UDINT(bS4HasIdx);
    bac.RPM_PROP_IDX[3] := nS4PropIdx;
    bac.TIMEOUT := tTimeout;
    bac.RPM_EXEC := bExecute;
    bac();
    bBusy := bac.RPM_BUSY;
    bDone := bac.RPM_DONE;
    nStatus := bac.RPM_STATUS;
    nErrId := bac.RPM_ERRID;
    nNRes := bac.RPM_NRES;
    i := 0;
    WHILE i < 8 DO
        nROType[i] := bac.RPM_R_OTYPE[i];
        nROInst[i] := bac.RPM_R_OINST[i];
        nRPropId[i] := bac.RPM_R_PROP[i];
        nRPropIdx[i] := bac.RPM_R_IDX[i];
        nRErrClass[i] := bac.RPM_R_ERR[i];
        nRErrCode[i] := bac.RPM_R_ERRC[i];
        nRValueType[i] := bac.RPM_R_VTYPE[i];
        nRValueLen[i] := bac.RPM_R_VLEN[i];
        pRValue[i] := bac.RPM_R_VAL[i];
        i := i + 1;
    END_WHILE;
    bError := (bac.RPM_ERRID <> 0) OR (bac.RPM_STATUS >= 2);
END_FUNCTION_BLOCK

// ---- ABI v4 event/alarm query wrapper ----
// One confirmed event/alarm service per bExecute rising edge,
// selected by nService: 3 = GetAlarmSummary, 29 =
// GetEventInformation (bHasCursor/nCurType/nCurInst = resume
// cursor), 0 = AcknowledgeAlarm (nProcId/nObjType/nObjInst/
// nEventState/nTod/sSource).  On ST_OK the Complex-ACK summary
// list lands in the EVT_S_* arrays (4 slots); AcknowledgeAlarm's
// Simple-ACK reports nNSum = 0.  Summary fields: nSState =
// eventState/alarmState enum, nSAcked = acknowledgedTransitions
// bitstring (packed big-endian, bit0 of first octet =
// to-offnormal), nSNotifyType/nSEnable = 4294967295 when absent,
// nSTStamp/nSPRio = first timestamp/priority with their counts.
FUNCTION_BLOCK FB_BACnet_EventQuery
VAR_INPUT
    sHost : STRING[15];
    nPort : UDINT := 47808;
    nService : UDINT;            // 3 / 29 / 0
    // AcknowledgeAlarm fields
    nProcId : UDINT;
    nObjType : UDINT;  nObjInst : UDINT;
    nEventState : UDINT;
    nTod : UDINT;                // hh<<24|mm<<16|ss<<8|cs
    sSource : STRING[31];
    // GetEventInformation resume cursor
    bHasCursor : BOOL;
    nCurType : UDINT;  nCurInst : UDINT;
    bExecute : BOOL;
    tTimeout : TIME := T#1S;
END_VAR
VAR_OUTPUT
    bBusy : BOOL;
    bDone : BOOL;
    bError : BOOL;
    nErrId : UDINT;
    nStatus : DINT;
    nNSum : UDINT;               // summaries decoded (may exceed 4)
    nMore : UDINT;               // GetEventInformation moreEvents
    nSOType : ARRAY[0..3] OF UDINT;
    nSOInst : ARRAY[0..3] OF UDINT;
    nSState : ARRAY[0..3] OF UDINT;
    nSAcked : ARRAY[0..3] OF UDINT;
    nSNotifyType : ARRAY[0..3] OF UDINT;  // 4294967295 = absent
    nSEnable : ARRAY[0..3] OF UDINT;
    nSTStampCnt : ARRAY[0..3] OF UDINT;
    nSTStamp : ARRAY[0..3] OF UDINT;
    nSPRioCnt : ARRAY[0..3] OF UDINT;
    nSPRio : ARRAY[0..3] OF UDINT;
END_VAR
VAR
    bac : FB_Bacnet;
    i : UDINT;
END_VAR
    bac.HOST := sHost;
    bac.PORT := nPort;
    bac.EVT_SVC := nService;
    bac.EVT_PROC := nProcId;
    bac.EVT_OBJ_TYPE := nObjType;
    bac.EVT_OBJ_INST := nObjInst;
    bac.EVT_STATE := nEventState;
    bac.EVT_TOD := nTod;
    bac.EVT_SRC := sSource;
    bac.EVT_HAS_CURSOR := bHasCursor;
    bac.EVT_CUR_TYPE := nCurType;
    bac.EVT_CUR_INST := nCurInst;
    bac.TIMEOUT := tTimeout;
    bac.EVT_EXEC := bExecute;
    bac();
    bBusy := bac.EVT_BUSY;
    bDone := bac.EVT_DONE;
    nStatus := bac.EVT_STATUS;
    nErrId := bac.EVT_ERRID;
    nNSum := bac.EVT_NSUM;
    nMore := bac.EVT_MORE;
    i := 0;
    WHILE i < 4 DO
        nSOType[i] := bac.EVT_S_OTYPE[i];
        nSOInst[i] := bac.EVT_S_OINST[i];
        nSState[i] := bac.EVT_S_STATE[i];
        nSAcked[i] := bac.EVT_S_ACKED[i];
        nSNotifyType[i] := bac.EVT_S_NTYPE[i];
        nSEnable[i] := bac.EVT_S_NENABLE[i];
        nSTStampCnt[i] := bac.EVT_S_NTSTAMP[i];
        nSTStamp[i] := bac.EVT_S_TSTAMP[i];
        nSPRioCnt[i] := bac.EVT_S_NPRIO[i];
        nSPRio[i] := bac.EVT_S_PRIO[i];
        i := i + 1;
    END_WHILE;
    bError := (bac.EVT_ERRID <> 0) OR (bac.EVT_STATUS >= 2);
END_FUNCTION_BLOCK
