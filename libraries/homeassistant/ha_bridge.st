// ha_bridge.st — Home Assistant integration over MQTT.
//
// FB_HaBridge is a single-block HA device bridge: one MQTT
// connection (tplc-mqtt / FB_Mqtt, with the service's built-in
// exponential-backoff auto-reconnect via OP10) hosting up to 16
// channels.  Each channel is one HA entity; configure them
// member-wise before Execute (same pattern as prof.SEG[i]):
//
//   br.CHAN[1].Kind  := 0;                    // sensor
//   br.CHAN[1].ObjId := 'boiler_temp';
//   br.CHAN[1].Name  := 'Boiler temperature';
//   br.CHAN[1].Unit  := 'degC';
//   br.CHAN[1].DevCls:= 'temperature';
//   br.CHAN[1].En    := TRUE;
//   ...
//   br.CHAN[2].Kind  := 2;                    // switch (bidirectional)
//   br.CHAN[2].ObjId := 'circulation_pump';
//   ...
//
// Works identically from ST, FBD and LD — all three compile to the
// same FB call + member writes.
//
// Channel kinds (CHAN[i].Kind):
//   0 sensor        PLC->HA   Value (LREAL) published to state topic
//   1 binary_sensor PLC->HA   BVal (BOOL) published ON/OFF
//   2 switch        both      BVal published; cmd topic -> Cmd
//                             (1=ON 2=OFF 3=TOGGLE), RxVal, HasMsg,
//                             Event pulse; AutoWr latches BVal
//   3 number        both      Value published; cmd -> RxVal (clamped
//                             MinV..MaxV), AutoWr latches Value
//   4 button        HA->PLC   cmd topic -> Event pulse (momentary)
//   5 text          both      Txt published; cmd -> RxTxt, AutoWr
//   6 event         HA->PLC   subscribes ObjId as topic (leading '/'
//                             = absolute, else tether/<Dev>/<ObjId>);
//                             any message -> Event pulse + RxTxt
//   7 ha_state      HA->PLC   mirrors an existing HA entity: subscribes
//                             Topic (e.g. the statestream topic
//                             homeassistant/<domain>/<obj>/state) and
//                             parses it into RxVal/RxTxt/OutValue.
//                             No discovery config and no state publish.
//   8 select        both      dropdown with fixed options (Opts,
//                             comma-separated). Txt published; cmd ->
//                             RxTxt + Cmd = 1-based option index
//                             (0 = not in list), AutoWr latches Txt
//   9 light         both      dimmer: BVal on/off published, Value
//                             brightness 0..100 published; cmd ON/OFF/
//                             TOGGLE -> Cmd 1/2/3, brightness cmd ->
//                             RxVal.  AutoWr couples the aspects:
//                             brightness>0 switches on, OFF zeroes the
//                             brightness, ON with 0 restores 100
//  10 cover         both      position 0..100 (Value) published; cmd
//                             OPEN/CLOSE/STOP -> Cmd 4/5/6, position
//                             cmd -> RxVal, AutoWr latches Value
//  11 climate       both      thermostat: Value = current temperature
//                             published, Value2 = target temperature
//                             (published; cmd -> RxVal, AutoWr latches
//                             Value2), Txt = hvac mode (published; cmd
//                             -> RxTxt + Cmd = mode index, AutoWr
//                             latches Txt).  Opts = mode list,
//                             empty -> off,heat,auto; MinV/MaxV ->
//                             min/max_temp, StepV -> temp_step
//
// CONFIGURE ONCE: write Kind/ObjId/Opts/En etc. under an `IF NOT init`
// guard (or VAR initial values).  The live fields — Txt, Value,
// Value2, BVal — are OWNED by the bridge while it runs: AutoWr
// command writes and user process writes both land there, and the
// state publisher diffs them every scan.  Re-assigning them every
// cycle silently stomps received commands (the generated ST from
// `tplc ha add` / the WebUI wizard already does this correctly).
//
// Topics:  state  tether/<Dev>/<ObjId>/state
//          cmd    tether/<Dev>/<ObjId>/set
//          avail  tether/<Dev>/avail   (retained ON/OFF)
//          light      brightness  <base>/br , cmd <base>/br/set
//          cover      position    <base>/pos , cmd <base>/pos/set
//          climate    current temp <base>/ct , target <base>/tt (+/set)
//                     mode          <base>/m  (+/set)
// HA MQTT discovery configs are published retained to
// homeassistant/<kind>/<Dev>/<ObjId>/config on every connect.
//
// Inputs (once per bridge): Dev (node/device id, also the HA
// device ids/name), Host, Port (0->1883 or 8883 for TLS),
// User/Pass/ClientId broker credentials ('' = anonymous/auto),
// ConnectMs (0->5000), MqttVer (3|5), Transport (0=auto tcp/ssl,
// 1=tcp, 2=ssl, 3=ws, 4=wss — WebSocket for cloud brokers such as
// AWS IoT / HiveMQ / EMQX; Host may carry a '/path' suffix for the
// WS upgrade path, default /mqtt), KeepAlive (0->60 s),
// Clean, TLS fields (UseTls/TlsInsecure/TlsCaFile/TlsCertFile/
// TlsKeyFile — ssl:// transport, Paho SSLOptions), last-will
// fields, BackoffMin/Max (ms, 0->service defaults 1000/30000),
// HbS heartbeat seconds (0=publish-on-change only).
//
// Outputs: Connected, Hdl, State (0 down/1 up), TxCnt/RxCnt,
// Err/ErrId.  NOTE: secure transport is MQTT over TLS (ssl://);
// wss:// is MQTT over WebSocket+TLS (Transport=4, Paho wss://).

// ---- string helpers ----

// LREAL -> "123.456" (3 decimals, no exponent)
FUNCTION F_HaRealStr : STRING[24]
VAR_INPUT
    f : LREAL; // analog value to format as decimal text
END_VAR
VAR
    neg : BOOL;
    ip : DINT;
    frac : DINT;
    d1 : DINT;
    d2 : DINT;
    d3 : DINT;
    digs : STRING[10];
    s : STRING[24];
END_VAR
    neg := f < 0.0;
    IF neg THEN f := -f; END_IF;
    ip := LREAL_TO_DINT(f);
    frac := LREAL_TO_DINT((f - DINT_TO_LREAL(ip)) * 1000.0 + 0.5);
    IF frac > 999 THEN
        ip := ip + 1;
        frac := 0;
    END_IF;
    digs := '0123456789';
    // integer part
    s := '';
    IF ip = 0 THEN
        s := '0';
    ELSE
        WHILE ip > 0 DO
            s := CONCAT(MID(digs, 1, (ip MOD 10) + 1), s);
            ip := ip / 10;
        END_WHILE;
    END_IF;
    // fraction: exactly 3 digits
    d1 := frac / 100;
    d2 := (frac MOD 100) / 10;
    d3 := frac MOD 10;
    s := CONCAT(s, '.');
    s := CONCAT(s, MID(digs, 1, d1 + 1));
    s := CONCAT(s, MID(digs, 1, d2 + 1));
    s := CONCAT(s, MID(digs, 1, d3 + 1));
    IF neg THEN s := CONCAT('-', s); END_IF;
    F_HaRealStr := s;
END_FUNCTION

// DINT -> decimal string (discovery numeric fields)
FUNCTION F_HaIntStr : STRING[16]
VAR_INPUT
    v : DINT; // integer value to format as decimal text
END_VAR
VAR
    neg : BOOL;
    digs : STRING[10];
    s : STRING[16];
END_VAR
    neg := v < 0;
    IF neg THEN v := -v; END_IF;
    digs := '0123456789';
    s := '';
    IF v = 0 THEN
        s := '0';
    ELSE
        WHILE v > 0 DO
            s := CONCAT(MID(digs, 1, (v MOD 10) + 1), s);
            v := v / 10;
        END_WHILE;
    END_IF;
    IF neg THEN s := CONCAT('-', s); END_IF;
    F_HaIntStr := s;
END_FUNCTION

// STRING -> LREAL: optional sign, int + up to 6 frac digits,
// stops at first non-numeric; invalid -> 0.0
FUNCTION F_HaStrReal : LREAL
VAR_INPUT
    s : STRING[63]; // numeric text to parse — '12.5' -> 12.5
END_VAR
VAR
    i : DINT;
    n : DINT;
    neg : BOOL;
    dot : BOOL;
    ip : LREAL;
    fp : LREAL;
    sc : LREAL;
    dig : DINT;
    c : STRING[1];
END_VAR
    F_HaStrReal := 0.0;
    n := LEN(s);
    i := 1;
    neg := FALSE;
    dot := FALSE;
    ip := 0.0;
    fp := 0.0;
    sc := 0.1;
    IF n >= 1 AND MID(s, 1, 1) = '-' THEN
        neg := TRUE;
        i := 2;
    END_IF;
    WHILE i <= n DO
        c := MID(s, 1, i);
        IF c = '.' AND NOT dot THEN
            dot := TRUE;
        ELSE
            dig := FIND('0123456789', c) - 1;
            IF dig < 0 THEN
                i := n + 1;
            ELSIF NOT dot THEN
                ip := ip * 10.0 + DINT_TO_LREAL(dig);
            ELSE
                fp := fp + DINT_TO_LREAL(dig) * sc;
                sc := sc * 0.1;
            END_IF;
        END_IF;
        i := i + 1;
    END_WHILE;
    F_HaStrReal := ip + fp;
    IF neg THEN F_HaStrReal := -F_HaStrReal; END_IF;
END_FUNCTION

// MQTT topic filter match: exact, '+' single level, '#' suffix.
// 'a/#' matches 'a/b', 'a/b/c'; '#' alone matches everything.
// ('a/#' does NOT match bare 'a' — edge case, documented.)
FUNCTION F_HaTopicMatch : BOOL
VAR_INPUT
    flt : STRING[127]; // subscription filter — a trailing '#' matches one topic level
    topic : STRING[127]; // received topic to test against the filter
END_VAR
VAR
    fi : DINT;
    ti : DINT;
    fn : DINT;
    tn : DINT;
    fc : STRING[1];
    tc : STRING[1];
    done : BOOL;
END_VAR
    F_HaTopicMatch := FALSE;
    fn := LEN(flt);
    tn := LEN(topic);
    fi := 1;
    ti := 1;
    done := FALSE;
    WHILE NOT done DO
        IF fi > fn THEN
            // filter exhausted: match iff topic exhausted too
            F_HaTopicMatch := ti > tn;
            done := TRUE;
        ELSIF ti > tn THEN
            done := TRUE;   // topic exhausted first -> no match
        ELSE
            fc := MID(flt, 1, fi);
            tc := MID(topic, 1, ti);
            IF fc = '#' THEN
                F_HaTopicMatch := TRUE;   // '#' matches the rest
                done := TRUE;
            ELSIF fc = '+' THEN
                // consume one topic level (up to next '/')
                WHILE ti <= tn AND MID(topic, 1, ti) <> '/' DO
                    ti := ti + 1;
                END_WHILE;
                fi := fi + 1;   // ti stays on '/' or past end
            ELSIF fc = tc THEN
                fi := fi + 1;
                ti := ti + 1;
            ELSE
                done := TRUE;
            END_IF;
        END_IF;
    END_WHILE;
END_FUNCTION

// topic builder: tether/<dev>/<obj><suf> — keeps the per-kind topic
// derivations below one-liners instead of CONCAT chains
FUNCTION F_HaTop : STRING[127]
VAR_INPUT
    dev : STRING[31]; // device id (Dev input)
    obj : STRING[31]; // channel object id
    suf : STRING[15]; // suffix incl. leading slash — '/state', '/br/set'
END_VAR
VAR
    t : STRING[127];
END_VAR
    t := CONCAT('tether/', dev);
    t := CONCAT(t, '/');
    t := CONCAT(t, obj);
    t := CONCAT(t, suf);
    F_HaTop := t;
END_FUNCTION

// escape a string for embedding in a JSON "..." literal — returns
// the quoted, escaped form.  STRING[260] out for STRING[127] in covers
// the all-quotes worst case (127*2+2 = 256).
FUNCTION F_HaJsonStr : STRING[260]
VAR_INPUT
    s : STRING[127];
END_VAR
VAR
    i : DINT;
    c : STRING[1];
    o : STRING[260];
END_VAR
    o := '"';
    FOR i := 1 TO LEN(s) DO
        c := MID(s, 1, i);
        IF c = '"' THEN
            o := CONCAT(o, '\"');
        ELSIF c = '\' THEN
            o := CONCAT(o, '\\');
        ELSE
            o := CONCAT(o, c);
        END_IF;
    END_FOR;
    o := CONCAT(o, '"');
    F_HaJsonStr := o;
END_FUNCTION

// comma-separated list -> JSON array literal: 'a, b,c' -> '["a","b","c"]'
// (tokens are space-trimmed, empty tokens dropped, JSON-escaped;
// options that would overflow the output cap are dropped whole)
FUNCTION F_HaJsonList : STRING[255]
VAR_INPUT
    csv : STRING[127]; // comma-separated tokens — 'off,heat,auto'
END_VAR
VAR
    i : DINT;
    n : DINT;
    c : STRING[1];
    tok : STRING[63];
    etok : STRING[260];
    o : STRING[255];
    first : BOOL;
END_VAR
    o := '[';
    first := TRUE;
    tok := '';
    n := LEN(csv);
    FOR i := 1 TO n + 1 DO
        IF i > n THEN
            c := ',';
        ELSE
            c := MID(csv, 1, i);
        END_IF;
        IF c = ',' THEN
            WHILE LEN(tok) > 0 AND LEFT(tok, 1) = ' ' DO
                tok := MID(tok, LEN(tok) - 1, 2);
            END_WHILE;
            WHILE LEN(tok) > 0 AND RIGHT(tok, 1) = ' ' DO
                tok := LEFT(tok, LEN(tok) - 1);
            END_WHILE;
            IF LEN(tok) > 0 THEN
                etok := F_HaJsonStr(tok);
                IF LEN(o) + LEN(etok) + 2 < 253 THEN
                    IF NOT first THEN o := CONCAT(o, ','); END_IF;
                    o := CONCAT(o, etok);
                    first := FALSE;
                END_IF;
            END_IF;
            tok := '';
        ELSE
            tok := CONCAT(tok, c);
        END_IF;
    END_FOR;
    o := CONCAT(o, ']');
    F_HaJsonList := o;
END_FUNCTION

// 1-based index of s in a comma-separated list, 0 when absent.
// Comparison is exact after space-trimming, case-sensitive.
FUNCTION F_HaListIndex : DINT
VAR_INPUT
    csv : STRING[127]; // comma-separated tokens — 'off,heat,auto'
    s : STRING[63]; // token to find
END_VAR
VAR
    i : DINT;
    n : DINT;
    c : STRING[1];
    tok : STRING[63];
    idx : DINT;
    hit : DINT;
END_VAR
    tok := '';
    idx := 0;
    hit := 0;
    n := LEN(csv);
    FOR i := 1 TO n + 1 DO
        IF i > n THEN
            c := ',';
        ELSE
            c := MID(csv, 1, i);
        END_IF;
        IF c = ',' THEN
            WHILE LEN(tok) > 0 AND LEFT(tok, 1) = ' ' DO
                tok := MID(tok, LEN(tok) - 1, 2);
            END_WHILE;
            WHILE LEN(tok) > 0 AND RIGHT(tok, 1) = ' ' DO
                tok := LEFT(tok, LEN(tok) - 1);
            END_WHILE;
            IF LEN(tok) > 0 THEN
                idx := idx + 1;
                IF tok = s AND hit = 0 THEN hit := idx; END_IF;
            END_IF;
            tok := '';
        ELSE
            tok := CONCAT(tok, c);
        END_IF;
    END_FOR;
    F_HaListIndex := hit;
END_FUNCTION

// ---- channel struct ----

// ST_HaChan — one HA entity channel inside FB_HaBridge.
// Config fields (user writes): En, Kind, ObjId, Name, Unit, DevCls,
// MinV, MaxV, StepV, Opts, Value, Value2, BVal, Txt, AutoWr.
// Runtime fields (bridge writes): HasMsg, MsgCnt, RxVal, RxTxt,
// Cmd, Event.
TYPE ST_HaChan : STRUCT
    En : BOOL;
    Kind : DINT;         // 0 sensor 1 binary 2 switch 3 number
                         // 4 button 5 text 6 event 7 ha_state
                         // 8 select 9 light 10 cover 11 climate
    ObjId : STRING[31];
    Name : STRING[31];
    Unit : STRING[15];
    DevCls : STRING[31];
    StatCls : STRING[31]; // state_class (measurement/total_increasing)
    Icon : STRING[31];    // mdi icon
    EntCat : STRING[15];  // entity_category (diagnostic/config)
    Prec : DINT;          // suggested_display_precision; -1 = omit
    Topic : STRING[127]; // kind 7: state topic to mirror
    MinV : LREAL;
    MaxV : LREAL;
    StepV : LREAL;
    Opts : STRING[127];  // kind 8: select options, kind 11: hvac modes
                         // (comma-separated; climate empty -> off,heat,auto)
    TempUnit : STRING[2]; // kind 11: 'C' or 'F' — HA temperature_unit;
                          // empty = HA system default
    AutoWr : BOOL;       // latch command value into published value
    Value : LREAL;       // published analog value (kinds 0,3,9 bri,10 pos,11 curr temp)
    Value2 : LREAL;      // kind 11: target temperature
    BVal : BOOL;         // published bool state (kinds 1,2,9 on/off)
    Txt : STRING[63];    // published text payload (kinds 5,8,11 mode)
    HasMsg : BOOL;       // runtime: message this scan
    MsgCnt : UDINT;      // runtime: messages received
    RxVal : LREAL;       // runtime: parsed numeric command
    RxTxt : STRING[63];  // runtime: received text/payload
    Cmd : DINT;          // runtime: 1 ON 2 OFF 3 TOGGLE (2,9),
                         // 4 OPEN 5 CLOSE 6 STOP (10),
                         // 1-based option/mode index (8,11)
    Event : BOOL;        // runtime: event pulse this scan
END_STRUCT
END_TYPE

// ======================= FB_HaBridge ==============================
FUNCTION_BLOCK FB_HaBridge
VAR_INPUT
    Execute : BOOL; // run enable — the bridge only communicates while TRUE
    CycleTime : LREAL; // scan period hint in seconds (reconnect/publish pacing)
    Dev : STRING[31]; // HA device name — every channel groups under it in the HA UI
    Host : STRING[63]; // broker host — ws/wss may append a '/path' suffix (default /mqtt)
    Port : UDINT; // broker port — 0 = scheme default (1883 tcp, 8883 ssl)
    User : STRING[63];        // broker username ('' = anonymous)
    Pass : STRING[127];       // broker password
    ClientId : STRING[63];    // '' = service auto id
    ConnectMs : UDINT;        // connect timeout ms; 0 -> 5000
    MqttVer : UDINT;          // 3 = MQTT 3.1.1, 5 = MQTT 5
    Transport : UDINT;       // 0=auto 1=tcp 2=ssl 3=ws 4=wss
    KeepAlive : UDINT; // keepalive seconds — 0 = 60; broker drops silent clients after 1.5x
    Clean : BOOL; // clean session — TRUE discards queued broker state on connect
    UseTls : BOOL; // TLS-encrypt the connection
    TlsInsecure : BOOL; // skip certificate verification (testing only!)
    TlsCaFile : STRING[63]; // CA certificate path for broker verification
    TlsCertFile : STRING[63]; // client certificate path (mutual TLS)
    TlsKeyFile : STRING[63]; // client private key path (mutual TLS)
    WillTopic : STRING[127]; // last-will topic — empty = none
    WillMsg : STRING[127]; // last-will payload
    WillQoS : UDINT; // last-will QoS 0/1/2
    WillRetain : BOOL; // retain the last-will message
    BackoffMin : UDINT;   // ms; 0 -> service default
    BackoffMax : UDINT;   // ms; 0 -> service default
    HbS : UDINT;          // heartbeat seconds; 0 = change-only
END_VAR
VAR_OUTPUT
    Connected : BOOL; // TRUE while the broker connection is up
    Err : BOOL; // TRUE when the last operation failed
    ErrId : UDINT; // error code of the last failure — 0 = none
    Hdl : UDINT; // MQTT service handle — diagnostics only
    State : DINT;         // 0 down, 1 up
    TxCnt : UDINT; // published message counter
    RxCnt : UDINT; // received message counter
END_VAR
VAR
    CHAN : ARRAY[1..16] OF ST_HaChan;
    ch : FB_Mqtt;
    conPrev : BOOL;
    connUp : BOOL;
    upPrev : BOOL;
    hbT : LREAL;
    i : DINT;
    rxN : DINT;
    got : BOOL;
    forcePub : BOOL;
    topic : STRING[127];
    pay : STRING[255];
    j : STRING[511]; // discovery JSON — pl_avail/pl_not_avail pushed past 255
    statT : STRING[127];
    cmdT : STRING[127];
    evtT : STRING[127];
    cfgT : STRING[127];
    avT : STRING[127];
    objT : STRING[31];
    devT : STRING[31];
    nmT : STRING[31];
    untT : STRING[15];
    clsT : STRING[31];
    rs : STRING[24];
    subT : STRING[127];   // secondary subscribe topic (multi-topic kinds)
    optT : STRING[127];   // effective options (climate default applied)
    compT : STRING[15];   // discovery component name (sensor/light/...)
    wantT : STRING[127];  // would-be config topic this scan
    optB : STRING[127];   // size-bounded option list for ops/modes JSON
    uq : STRING[64];      // dev-object uniq_id payload
    lp : DINT;            // last-comma scan for option truncation
    pp : DINT;
    skipDisc : BOOL;      // discovery JSON can't be made valid — give up
    asp : DINT;           // aspect index: matched topic / publish loop
    okA : BOOL;
    okB : BOOL;
    nPub : DINT;
    pubT : ARRAY[1..3] OF STRING[127];
    pubP : ARRAY[1..3] OF STRING[255];
    pubGo : ARRAY[1..3] OF BOOL;
    subOk : ARRAY[1..16] OF BOOL;
    discOk : ARRAY[1..16] OF BOOL;
    cfgPub : ARRAY[1..16] OF STRING[127]; // last discovery config topic published
    lastInit : ARRAY[1..16] OF BOOL;
    lastV : ARRAY[1..16] OF LREAL;
    lastV2 : ARRAY[1..16] OF LREAL;
    lastB : ARRAY[1..16] OF BOOL;
    lastT : ARRAY[1..16] OF STRING[63];
END_VAR
    Err := FALSE;
    ErrId := 0;
    // runtime pulses are 1-scan: clear every scan
    FOR i := 1 TO 16 DO
        CHAN[i].HasMsg := FALSE;
        CHAN[i].Event := FALSE;
    END_FOR;
    // ---- connection lifecycle (edge on Execute) ----
    IF Execute AND NOT conPrev THEN
        ch.OP := 1;
        ch.HOST := Host;
        IF Port > 0 THEN ch.PORT := Port; ELSE ch.PORT := 1883; END_IF;
        IF Clean THEN ch.CLEAN := 1; ELSE ch.CLEAN := 0; END_IF;
        IF KeepAlive > 0 THEN ch.KEEPALIVE := KeepAlive;
        ELSE ch.KEEPALIVE := 60; END_IF;
        IF LEN(WillTopic) > 0 THEN
            ch.WILLTOPIC := WillTopic;
            ch.WILLPAYLOAD := WillMsg;
            ch.WILLQOS := WillQoS;
            IF WillRetain THEN ch.WILLRETAIN := 1;
            ELSE ch.WILLRETAIN := 0; END_IF;
        ELSE
            // default last will: mark the device unavailable on an
            // ungraceful drop.  Without it the retained avail=ON
            // outlives the client and HA keeps showing a dead entity
            // as available — commands then vanish silently.
            ch.WILLTOPIC := CONCAT('tether/', Dev);
            ch.WILLTOPIC := CONCAT(ch.WILLTOPIC, '/avail');
            ch.WILLPAYLOAD := 'OFF';
            ch.WILLQOS := 1;
            ch.WILLRETAIN := 1;
        END_IF;
        ch.USERNAME := User;
        ch.PASSWORD := Pass;
        ch.CLIENTID := ClientId;
        ch.CONNECTMS := ConnectMs;
        ch.MQTTVER := MqttVer;
        ch.TRANSPORT := Transport;
        IF UseTls THEN ch.USETLS := 1; ELSE ch.USETLS := 0; END_IF;
        IF TlsInsecure THEN ch.TLSINSECURE := 1;
        ELSE ch.TLSINSECURE := 0; END_IF;
        ch.TLSCAFILE := TlsCaFile;
        ch.TLSCERTFILE := TlsCertFile;
        ch.TLSKEYFILE := TlsKeyFile;
        ch();
        IF ch.STATUS = 0 THEN
            Hdl := ch.HANDLE;
            connUp := TRUE;
            // service-side exponential-backoff auto-reconnect
            ch.OP := 10;
            ch.HANDLE := Hdl;
            ch.BACKOFFMIN := BackoffMin;
            ch.BACKOFFMAX := BackoffMax;
            ch.BACKOFFEN := 1;
            ch();
        ELSE
            Err := TRUE;
            ErrId := ch.ERRID;
        END_IF;
    END_IF;
    IF NOT Execute AND conPrev THEN
        // graceful disconnect: avail OFF (retained) then DISCONNECT
        IF connUp THEN
            pay := 'OFF';
            avT := CONCAT('tether/', Dev);
            avT := CONCAT(avT, '/avail');
            ch.OP := 4;
            ch.HANDLE := Hdl;
            ch.TOPIC := avT;
            ch.PAYLOAD := pay;
            ch.QOS := 0;
            ch.FLG_RETAIN := 1;
            ch();
        END_IF;
        ch.OP := 2;
        ch.HANDLE := Hdl;
        ch();
        connUp := FALSE;
        Hdl := 0;
        Connected := FALSE;
        State := 0;
    END_IF;
    conPrev := Execute;
    IF NOT connUp THEN
        Connected := FALSE;
        State := 0;
    ELSE
        // ---- liveness poll (service auto-reconnects on drop) ----
        ch.OP := 8;
        ch.HANDLE := Hdl;
        ch();
        Connected := ch.CONNECTED <> 0;
        IF Connected THEN State := 1; ELSE State := 0; END_IF;
        IF Connected AND NOT upPrev THEN
            // (re)subscribe everything + republish discovery/avail
            FOR i := 1 TO 16 DO
                subOk[i] := FALSE;
                discOk[i] := FALSE;
            END_FOR;
            pay := 'ON';
            avT := CONCAT('tether/', Dev);
            avT := CONCAT(avT, '/avail');
            ch.OP := 4;
            ch.HANDLE := Hdl;
            ch.TOPIC := avT;
            ch.PAYLOAD := pay;
            ch.QOS := 0;
            ch.FLG_RETAIN := 1;
            ch();
            TxCnt := TxCnt + 1;
        END_IF;
        upPrev := Connected;
    END_IF;
    IF NOT (Execute AND connUp AND Connected) THEN
        RETURN;   // pulses already cleared above
    END_IF;
    // shared topic prefixes
    devT := Dev;
    avT := CONCAT('tether/', devT);
    avT := CONCAT(avT, '/avail');
    // ---- heartbeat ----
    hbT := hbT + CycleTime;
    forcePub := FALSE;
    IF HbS > 0 AND hbT >= DINT_TO_LREAL(HbS) THEN
        forcePub := TRUE;
        hbT := 0.0;
    END_IF;
    // ---- per-channel: topics, discovery, subscribe, publish ----
    FOR i := 1 TO 16 DO
        // ---- discovery retraction ----
        // A disabled channel or a moved config topic (ObjId/Kind/Dev
        // rename) must publish an EMPTY retained payload on the old
        // config topic — otherwise HA keeps the orphan entity
        // forever (retained configs outlive the publisher).
        wantT := '';
        IF CHAN[i].En AND (LEN(CHAN[i].ObjId) > 0 OR LEN(CHAN[i].Topic) > 0)
           AND (CHAN[i].Kind <= 5 OR CHAN[i].Kind >= 8) THEN
            compT := '';
            CASE CHAN[i].Kind OF
                0: compT := 'sensor';
                1: compT := 'binary_sensor';
                2: compT := 'switch';
                3: compT := 'number';
                4: compT := 'button';
                5: compT := 'text';
                8: compT := 'select';
                9: compT := 'light';
                10: compT := 'cover';
                11: compT := 'climate';
            END_CASE;
            IF LEN(compT) > 0 THEN
                objT := CHAN[i].ObjId;
                wantT := CONCAT('homeassistant/', compT);
                wantT := CONCAT(wantT, '/');
                wantT := CONCAT(wantT, devT);
                wantT := CONCAT(wantT, '/');
                wantT := CONCAT(wantT, objT);
                wantT := CONCAT(wantT, '/config');
            END_IF;
        END_IF;
        IF LEN(cfgPub[i]) > 0 AND wantT <> cfgPub[i] THEN
            ch.OP := 4;
            ch.HANDLE := Hdl;
            ch.TOPIC := cfgPub[i];
            ch.PAYLOAD := '';
            ch.QOS := 0;
            ch.FLG_RETAIN := 1;
            ch();
            cfgPub[i] := '';
            discOk[i] := FALSE;
            subOk[i] := FALSE;
        END_IF;
        IF CHAN[i].En AND (LEN(CHAN[i].ObjId) > 0 OR LEN(CHAN[i].Topic) > 0) THEN
            objT := CHAN[i].ObjId;
            statT := F_HaTop(devT, objT, '/state');
            cmdT := F_HaTop(devT, objT, '/set');
            // effective options: climate falls back to a mode default
            IF CHAN[i].Kind = 11 AND LEN(CHAN[i].Opts) = 0 THEN
                optT := 'off,heat,auto';
            ELSE
                optT := CHAN[i].Opts;
            END_IF;
            // event / ha_state kinds: leading '/' in ObjId = absolute topic
            evtT := '';
            IF CHAN[i].Kind = 6 OR CHAN[i].Kind = 7 THEN
                IF CHAN[i].Kind = 7 AND LEN(CHAN[i].Topic) > 0 THEN
                    evtT := CHAN[i].Topic;
                ELSIF MID(objT, 1, 1) = '/' THEN
                    evtT := MID(objT, LEN(objT) - 1, 2);
                ELSE
                    evtT := CONCAT('tether/', devT);
                    evtT := CONCAT(evtT, '/');
                    evtT := CONCAT(evtT, objT);
                    IF CHAN[i].Kind = 7 THEN
                        evtT := CONCAT(evtT, '/state');
                    END_IF;
                END_IF;
            END_IF;
            // subscribe command/event/state topics once per connect —
            // multi-aspect kinds carry a secondary topic (subT)
            IF (CHAN[i].Kind >= 2 AND CHAN[i].Kind <= 11)
               AND NOT subOk[i] THEN
                topic := cmdT;
                subT := '';
                IF CHAN[i].Kind >= 6 AND CHAN[i].Kind <= 7 THEN
                    topic := evtT;
                ELSIF CHAN[i].Kind = 9 THEN
                    subT := F_HaTop(devT, objT, '/br/set');
                ELSIF CHAN[i].Kind = 10 THEN
                    subT := F_HaTop(devT, objT, '/pos/set');
                ELSIF CHAN[i].Kind = 11 THEN
                    topic := F_HaTop(devT, objT, '/m/set');
                    subT := F_HaTop(devT, objT, '/tt/set');
                END_IF;
                okA := TRUE;
                IF LEN(topic) > 0 THEN
                    ch.OP := 5;
                    ch.HANDLE := Hdl;
                    ch.TOPIC := topic;
                    ch.QOS := 0;
                    ch();
                    okA := ch.STATUS = 0;
                END_IF;
                okB := TRUE;
                IF LEN(subT) > 0 THEN
                    ch.OP := 5;
                    ch.HANDLE := Hdl;
                    ch.TOPIC := subT;
                    ch.QOS := 0;
                    ch();
                    okB := ch.STATUS = 0;
                END_IF;
                subOk[i] := okA AND okB;
            END_IF;
            // discovery config (retained) once per connect
            IF (CHAN[i].Kind <= 5 OR CHAN[i].Kind >= 8) AND NOT discOk[i] THEN
                nmT := CHAN[i].Name;
                untT := CHAN[i].Unit;
                clsT := CHAN[i].DevCls;
                skipDisc := FALSE;
                j := '{"name":';
                j := CONCAT(j, F_HaJsonStr(nmT));
                CASE CHAN[i].Kind OF
                    0, 1, 2, 3, 5, 8, 9:
                        j := CONCAT(j, ',"stat_t":');
                        j := CONCAT(j, F_HaJsonStr(statT));
                    ELSE
                END_CASE;
                IF (CHAN[i].Kind >= 2 AND CHAN[i].Kind <= 5)
                   OR CHAN[i].Kind = 8 OR CHAN[i].Kind = 9
                   OR CHAN[i].Kind = 10 THEN
                    j := CONCAT(j, ',"cmd_t":');
                    j := CONCAT(j, F_HaJsonStr(cmdT));
                END_IF;
                // ---- kind-specific topics/config ----
                IF CHAN[i].Kind = 8 THEN
                    // bound the option list to the payload cap —
                    // drop trailing options at a comma boundary rather
                    // than lose the whole entity to the size skip; a
                    // select with zero options is broken, so skip it
                    optB := optT;
                    WHILE LEN(optB) > 0
                          AND LEN(j) + 2 * LEN(optB) + 16 >= 500 DO
                        lp := 0;
                        FOR pp := 1 TO LEN(optB) DO
                            IF MID(optB, 1, pp) = ',' THEN lp := pp; END_IF;
                        END_FOR;
                        IF lp <= 1 THEN optB := '';
                        ELSE optB := LEFT(optB, lp - 1); END_IF;
                    END_WHILE;
                    IF LEN(optB) = 0 THEN
                        skipDisc := TRUE;
                    ELSE
                        j := CONCAT(j, ',"ops":');
                        j := CONCAT(j, F_HaJsonList(optB));
                    END_IF;
                END_IF;
                IF CHAN[i].Kind = 9 THEN
                    j := CONCAT(j, ',"bri_stat_t":');
                    j := CONCAT(j, F_HaJsonStr(F_HaTop(devT, objT, '/br')));
                    j := CONCAT(j, ',"bri_cmd_t":');
                    j := CONCAT(j, F_HaJsonStr(F_HaTop(devT, objT, '/br/set')));
                    j := CONCAT(j, ',"bri_scl":100');
                END_IF;
                IF CHAN[i].Kind = 10 THEN
                    j := CONCAT(j, ',"pos_t":');
                    j := CONCAT(j, F_HaJsonStr(F_HaTop(devT, objT, '/pos')));
                    j := CONCAT(j, ',"set_pos_t":');
                    j := CONCAT(j, F_HaJsonStr(F_HaTop(devT, objT, '/pos/set')));
                END_IF;
                IF CHAN[i].Kind = 11 THEN
                    j := CONCAT(j, ',"curr_temp_t":');
                    j := CONCAT(j, F_HaJsonStr(F_HaTop(devT, objT, '/ct')));
                    j := CONCAT(j, ',"temp_stat_t":');
                    j := CONCAT(j, F_HaJsonStr(F_HaTop(devT, objT, '/tt')));
                    j := CONCAT(j, ',"temp_cmd_t":');
                    j := CONCAT(j, F_HaJsonStr(F_HaTop(devT, objT, '/tt/set')));
                    j := CONCAT(j, ',"mode_stat_t":');
                    j := CONCAT(j, F_HaJsonStr(F_HaTop(devT, objT, '/m')));
                    j := CONCAT(j, ',"mode_cmd_t":');
                    j := CONCAT(j, F_HaJsonStr(F_HaTop(devT, objT, '/m/set')));
                    // modes get the same size bound — climate falls
                    // back to its default mode list when nothing fits
                    optB := optT;
                    WHILE LEN(optB) > 0
                          AND LEN(j) + 2 * LEN(optB) + 16 >= 500 DO
                        lp := 0;
                        FOR pp := 1 TO LEN(optB) DO
                            IF MID(optB, 1, pp) = ',' THEN lp := pp; END_IF;
                        END_FOR;
                        IF lp <= 1 THEN optB := '';
                        ELSE optB := LEFT(optB, lp - 1); END_IF;
                    END_WHILE;
                    IF LEN(optB) = 0 THEN optB := 'off,heat,auto'; END_IF;
                    j := CONCAT(j, ',"modes":');
                    j := CONCAT(j, F_HaJsonList(optB));
                    IF CHAN[i].MaxV > CHAN[i].MinV THEN
                        rs := F_HaRealStr(CHAN[i].MinV);
                        j := CONCAT(j, ',"min_temp":');
                        j := CONCAT(j, rs);
                        rs := F_HaRealStr(CHAN[i].MaxV);
                        j := CONCAT(j, ',"max_temp":');
                        j := CONCAT(j, rs);
                    END_IF;
                    IF CHAN[i].StepV > 0.0 THEN
                        rs := F_HaRealStr(CHAN[i].StepV);
                        j := CONCAT(j, ',"temp_step":');
                        j := CONCAT(j, rs);
                    END_IF;
                    IF LEN(CHAN[i].TempUnit) > 0 THEN
                        j := CONCAT(j, ',"temp_unit":');
                        j := CONCAT(j, F_HaJsonStr(CHAN[i].TempUnit));
                    END_IF;
                END_IF;
                // ---- numeric decorations (sensor/number) ----
                IF CHAN[i].Kind = 0 OR CHAN[i].Kind = 3 THEN
                    IF LEN(untT) > 0 THEN
                        j := CONCAT(j, ',"unit_of_measurement":');
                        j := CONCAT(j, F_HaJsonStr(untT));
                    END_IF;
                    IF LEN(CHAN[i].StatCls) > 0
                       AND LEN(j) + 2 * LEN(CHAN[i].StatCls) + 20 < 500 THEN
                        j := CONCAT(j, ',"stat_cla":');
                        j := CONCAT(j, F_HaJsonStr(CHAN[i].StatCls));
                    END_IF;
                    IF CHAN[i].MaxV > CHAN[i].MinV THEN
                        rs := F_HaRealStr(CHAN[i].MinV);
                        j := CONCAT(j, ',"min":');
                        j := CONCAT(j, rs);
                        rs := F_HaRealStr(CHAN[i].MaxV);
                        j := CONCAT(j, ',"max":');
                        j := CONCAT(j, rs);
                    END_IF;
                    IF CHAN[i].Kind = 3 AND CHAN[i].StepV > 0.0 THEN
                        rs := F_HaRealStr(CHAN[i].StepV);
                        j := CONCAT(j, ',"step":');
                        j := CONCAT(j, rs);
                    END_IF;
                END_IF;
                // device_class: sensor/binary_sensor/switch/number/cover
                IF CHAN[i].Kind = 0 OR CHAN[i].Kind = 1
                   OR CHAN[i].Kind = 2 OR CHAN[i].Kind = 3
                   OR CHAN[i].Kind = 10 THEN
                    IF LEN(clsT) > 0 THEN
                        j := CONCAT(j, ',"dev_cla":');
                        j := CONCAT(j, F_HaJsonStr(clsT));
                    END_IF;
                END_IF;
                // ---- generic decorations (all discovery kinds) ----
                IF LEN(CHAN[i].Icon) > 0
                   AND LEN(j) + 2 * LEN(CHAN[i].Icon) + 14 < 500 THEN
                    j := CONCAT(j, ',"ic":');
                    j := CONCAT(j, F_HaJsonStr(CHAN[i].Icon));
                END_IF;
                IF LEN(CHAN[i].EntCat) > 0
                   AND LEN(j) + 2 * LEN(CHAN[i].EntCat) + 18 < 500 THEN
                    j := CONCAT(j, ',"ent_cat":');
                    j := CONCAT(j, F_HaJsonStr(CHAN[i].EntCat));
                END_IF;
                // suggested_display_precision is a sensor/number-only
                // key — emitting it elsewhere wastes ~20 payload bytes
                // (the STRING[511] cap is what pushes climate configs
                // like tplc_hmi/e2e_thermo over the 500 guard)
                IF (CHAN[i].Kind = 0 OR CHAN[i].Kind = 3)
                   AND CHAN[i].Prec >= 0 AND LEN(j) + 26 < 500 THEN
                    j := CONCAT(j, ',"sug_dsp_prc":');
                    j := CONCAT(j, F_HaIntStr(CHAN[i].Prec));
                END_IF;
                j := CONCAT(j, ',"avty_t":');
                j := CONCAT(j, F_HaJsonStr(avT));
                // HA defaults payload_available/not_available to
                // online/offline — declare our ON/OFF explicitly or the
                // entity renders unavailable and cannot be toggled.
                j := CONCAT(j, ',"pl_avail":"ON","pl_not_avail":"OFF"');
                j := CONCAT(j, ',"dev":{"ids":[');
                j := CONCAT(j, F_HaJsonStr(devT));
                j := CONCAT(j, '],"name":');
                j := CONCAT(j, F_HaJsonStr(devT));
                j := CONCAT(j, '},"uniq_id":');
                uq := CONCAT(devT, '-');
                uq := CONCAT(uq, objT);
                j := CONCAT(j, F_HaJsonStr(uq));
                j := CONCAT(j, '}');
                // topic: homeassistant/<comp>/<dev>/<obj>/config
                topic := '';
                CASE CHAN[i].Kind OF
                    0: topic := 'sensor';
                    1: topic := 'binary_sensor';
                    2: topic := 'switch';
                    3: topic := 'number';
                    4: topic := 'button';
                    5: topic := 'text';
                    8: topic := 'select';
                    9: topic := 'light';
                    10: topic := 'cover';
                    11: topic := 'climate';
                END_CASE;
                // j/PAYLOAD are STRING[511] — LEN 511 means CONCAT
                // truncated mid-JSON, so only publish strictly below
                IF LEN(j) < 511 AND LEN(topic) > 0 AND NOT skipDisc THEN
                    cfgT := CONCAT('homeassistant/', topic);
                    cfgT := CONCAT(cfgT, '/');
                    cfgT := CONCAT(cfgT, devT);
                    cfgT := CONCAT(cfgT, '/');
                    cfgT := CONCAT(cfgT, objT);
                    cfgT := CONCAT(cfgT, '/config');
                    ch.OP := 4;
                    ch.HANDLE := Hdl;
                    ch.TOPIC := cfgT;
                    ch.PAYLOAD := j;
                    ch.QOS := 0;
                    ch.FLG_RETAIN := 1;
                    ch();
                    IF ch.STATUS = 0 THEN
                        discOk[i] := TRUE;
                        cfgPub[i] := cfgT;
                        TxCnt := TxCnt + 1;
                    END_IF;
                ELSE
                    // oversized JSON (the MQTT payload cap truncates at
                    // 511) is deterministic — retrying hotloops and
                    // publishing it would hand HA invalid JSON.  Give
                    // up on discovery for this channel: shorten Dev/
                    // ObjId or drop decorations.
                    discOk[i] := TRUE;
                END_IF;
            END_IF;
            // publish state on change or heartbeat — multi-aspect
            // kinds (9 light, 11 climate) collect up to three
            // (topic, payload) pairs, then publish in one loop
            IF (CHAN[i].Kind <= 5 AND CHAN[i].Kind <> 4)
               OR CHAN[i].Kind >= 8 THEN
                nPub := 0;
                CASE CHAN[i].Kind OF
                    0, 3:
                        nPub := 1;
                        pubT[1] := statT;
                        pubP[1] := F_HaRealStr(CHAN[i].Value);
                        pubGo[1] := forcePub OR NOT lastInit[i]
                                    OR CHAN[i].Value <> lastV[i];
                        lastV[i] := CHAN[i].Value;
                    1, 2:
                        nPub := 1;
                        pubT[1] := statT;
                        IF CHAN[i].BVal THEN pubP[1] := 'ON';
                        ELSE pubP[1] := 'OFF'; END_IF;
                        pubGo[1] := forcePub OR NOT lastInit[i]
                                    OR CHAN[i].BVal <> lastB[i];
                        lastB[i] := CHAN[i].BVal;
                    5, 8:
                        nPub := 1;
                        pubT[1] := statT;
                        pubP[1] := CHAN[i].Txt;
                        pubGo[1] := forcePub OR NOT lastInit[i]
                                    OR CHAN[i].Txt <> lastT[i];
                        lastT[i] := CHAN[i].Txt;
                    9:
                        nPub := 2;
                        pubT[1] := statT;
                        IF CHAN[i].BVal THEN pubP[1] := 'ON';
                        ELSE pubP[1] := 'OFF'; END_IF;
                        pubGo[1] := forcePub OR NOT lastInit[i]
                                    OR CHAN[i].BVal <> lastB[i];
                        lastB[i] := CHAN[i].BVal;
                        pubT[2] := F_HaTop(devT, objT, '/br');
                        pubP[2] := F_HaIntStr(LREAL_TO_DINT(CHAN[i].Value + 0.5));
                        pubGo[2] := forcePub OR NOT lastInit[i]
                                    OR CHAN[i].Value <> lastV[i];
                        lastV[i] := CHAN[i].Value;
                    10:
                        nPub := 1;
                        pubT[1] := F_HaTop(devT, objT, '/pos');
                        pubP[1] := F_HaIntStr(LREAL_TO_DINT(CHAN[i].Value + 0.5));
                        pubGo[1] := forcePub OR NOT lastInit[i]
                                    OR CHAN[i].Value <> lastV[i];
                        lastV[i] := CHAN[i].Value;
                    11:
                        nPub := 3;
                        pubT[1] := F_HaTop(devT, objT, '/ct');
                        pubP[1] := F_HaRealStr(CHAN[i].Value);
                        pubGo[1] := forcePub OR NOT lastInit[i]
                                    OR CHAN[i].Value <> lastV[i];
                        lastV[i] := CHAN[i].Value;
                        pubT[2] := F_HaTop(devT, objT, '/tt');
                        pubP[2] := F_HaRealStr(CHAN[i].Value2);
                        pubGo[2] := forcePub OR NOT lastInit[i]
                                    OR CHAN[i].Value2 <> lastV2[i];
                        lastV2[i] := CHAN[i].Value2;
                        pubT[3] := F_HaTop(devT, objT, '/m');
                        pubP[3] := CHAN[i].Txt;
                        pubGo[3] := forcePub OR NOT lastInit[i]
                                    OR CHAN[i].Txt <> lastT[i];
                        lastT[i] := CHAN[i].Txt;
                    ELSE
                END_CASE;
                FOR asp := 1 TO 3 DO
                    IF asp <= nPub AND pubGo[asp] THEN
                        ch.OP := 4;
                        ch.HANDLE := Hdl;
                        ch.TOPIC := pubT[asp];
                        ch.PAYLOAD := pubP[asp];
                        ch.QOS := 0;
                        // retained last-state: HA subscribes entity
                        // topics asynchronously after processing the
                        // discovery config — a one-shot non-retained
                        // publish races that and leaves the entity
                        // 'unknown' until the next value change.  The
                        // retained avail OFF on disconnect still marks
                        // liveness, so a stale state never shows live.
                        ch.FLG_RETAIN := 1;
                        ch();
                        IF ch.STATUS = 0 THEN
                            lastInit[i] := TRUE;
                            TxCnt := TxCnt + 1;
                        END_IF;
                    END_IF;
                END_FOR;
            END_IF;
        END_IF;
    END_FOR;
    // ---- receive: up to 8 messages per scan, dispatch by topic ----
    rxN := 0;
    WHILE rxN < 8 DO
        ch.OP := 7;
        ch.HANDLE := Hdl;
        ch();
        IF ch.STATUS <> 0 THEN
            rxN := 8;
        ELSE
            topic := ch.RXTOPIC;
            pay := ch.RXPAYLOAD;
            got := FALSE;
            FOR i := 1 TO 16 DO
                IF CHAN[i].En AND CHAN[i].Kind >= 2
                   AND CHAN[i].Kind <= 11 THEN
                    // rebuild this channel's subscribe topics; asp
                    // records which aspect matched (1 primary, 2
                    // secondary — brightness/position/target-temp)
                    objT := CHAN[i].ObjId;
                    cmdT := F_HaTop(devT, objT, '/set');
                    IF CHAN[i].Kind = 11 AND LEN(CHAN[i].Opts) = 0 THEN
                        optT := 'off,heat,auto';
                    ELSE
                        optT := CHAN[i].Opts;
                    END_IF;
                    evtT := '';
                    IF CHAN[i].Kind = 6 OR CHAN[i].Kind = 7 THEN
                        IF CHAN[i].Kind = 7 AND LEN(CHAN[i].Topic) > 0 THEN
                            evtT := CHAN[i].Topic;
                        ELSIF MID(objT, 1, 1) = '/' THEN
                            evtT := MID(objT, LEN(objT) - 1, 2);
                        ELSE
                            evtT := CONCAT('tether/', devT);
                            evtT := CONCAT(evtT, '/');
                            evtT := CONCAT(evtT, objT);
                            IF CHAN[i].Kind = 7 THEN
                                evtT := CONCAT(evtT, '/state');
                            END_IF;
                        END_IF;
                    END_IF;
                    asp := 0;
                    IF CHAN[i].Kind = 6 OR CHAN[i].Kind = 7 THEN
                        IF F_HaTopicMatch(evtT, topic) THEN asp := 1; END_IF;
                    ELSIF CHAN[i].Kind = 9 THEN
                        IF F_HaTopicMatch(F_HaTop(devT, objT, '/br/set'), topic) THEN
                            asp := 2;
                        ELSIF F_HaTopicMatch(cmdT, topic) THEN
                            asp := 1;
                        END_IF;
                    ELSIF CHAN[i].Kind = 10 THEN
                        IF F_HaTopicMatch(F_HaTop(devT, objT, '/pos/set'), topic) THEN
                            asp := 2;
                        ELSIF F_HaTopicMatch(cmdT, topic) THEN
                            asp := 1;
                        END_IF;
                    ELSIF CHAN[i].Kind = 11 THEN
                        IF F_HaTopicMatch(F_HaTop(devT, objT, '/tt/set'), topic) THEN
                            asp := 2;
                        ELSIF F_HaTopicMatch(F_HaTop(devT, objT, '/m/set'), topic) THEN
                            asp := 1;
                        END_IF;
                    ELSE
                        IF F_HaTopicMatch(cmdT, topic) THEN asp := 1; END_IF;
                    END_IF;
                    IF asp > 0 THEN
                        got := TRUE;
                        CHAN[i].MsgCnt := CHAN[i].MsgCnt + 1;
                        CHAN[i].RxTxt := LEFT(pay, 63);
                        CHAN[i].Event := TRUE;
                        CHAN[i].HasMsg := TRUE;
                        CHAN[i].Cmd := 0;
                        CASE CHAN[i].Kind OF
                            2, 9: // switch / light on-off (+brightness asp 2)
                                IF CHAN[i].Kind = 9 AND asp = 2 THEN
                                    // brightness command 0..100 — a
                                    // positive brightness implies ON
                                    CHAN[i].RxVal := F_HaStrReal(pay);
                                    IF CHAN[i].RxVal < 0.0 THEN
                                        CHAN[i].RxVal := 0.0;
                                    END_IF;
                                    IF CHAN[i].RxVal > 100.0 THEN
                                        CHAN[i].RxVal := 100.0;
                                    END_IF;
                                    IF CHAN[i].AutoWr THEN
                                        CHAN[i].Value := CHAN[i].RxVal;
                                        CHAN[i].BVal := CHAN[i].RxVal > 0.0;
                                    END_IF;
                                ELSE
                                    IF LEFT(pay, 2) = 'ON'
                                       OR LEFT(pay, 1) = '1' THEN
                                        CHAN[i].Cmd := 1;
                                        CHAN[i].RxVal := 1.0;
                                    ELSIF LEFT(pay, 3) = 'OFF'
                                          OR LEFT(pay, 1) = '0' THEN
                                        CHAN[i].Cmd := 2;
                                        CHAN[i].RxVal := 0.0;
                                    ELSIF LEFT(pay, 6) = 'TOGGLE' THEN
                                        CHAN[i].Cmd := 3;
                                        CHAN[i].RxVal := -1.0;
                                    END_IF;
                                    IF CHAN[i].AutoWr AND CHAN[i].Cmd > 0 THEN
                                        IF CHAN[i].Cmd = 1 THEN
                                            CHAN[i].BVal := TRUE;
                                        ELSIF CHAN[i].Cmd = 2 THEN
                                            CHAN[i].BVal := FALSE;
                                        ELSE
                                            CHAN[i].BVal := NOT CHAN[i].BVal;
                                        END_IF;
                                        // light couples the aspects:
                                        // OFF zeroes the brightness,
                                        // ON at 0 restores full
                                        IF CHAN[i].Kind = 9 THEN
                                            IF CHAN[i].BVal THEN
                                                IF CHAN[i].Value <= 0.0 THEN
                                                    CHAN[i].Value := 100.0;
                                                END_IF;
                                            ELSE
                                                CHAN[i].Value := 0.0;
                                            END_IF;
                                        END_IF;
                                    END_IF;
                                END_IF;
                            3: // number
                                CHAN[i].RxVal := F_HaStrReal(pay);
                                IF CHAN[i].RxVal < CHAN[i].MinV THEN
                                    CHAN[i].RxVal := CHAN[i].MinV;
                                END_IF;
                                IF CHAN[i].RxVal > CHAN[i].MaxV
                                   AND CHAN[i].MaxV > CHAN[i].MinV THEN
                                    CHAN[i].RxVal := CHAN[i].MaxV;
                                END_IF;
                                IF CHAN[i].AutoWr THEN
                                    CHAN[i].Value := CHAN[i].RxVal;
                                END_IF;
                            5: // text
                                IF CHAN[i].AutoWr THEN
                                    CHAN[i].Txt := LEFT(pay, 63);
                                END_IF;
                            8: // select — payload is the option string;
                               // Cmd carries the 1-based list index
                                CHAN[i].Cmd := F_HaListIndex(optT, LEFT(pay, 63));
                                IF CHAN[i].AutoWr THEN
                                    CHAN[i].Txt := LEFT(pay, 63);
                                END_IF;
                            10: // cover — OPEN/CLOSE/STOP or position
                                IF asp = 2 THEN
                                    CHAN[i].RxVal := F_HaStrReal(pay);
                                    IF CHAN[i].RxVal < 0.0 THEN
                                        CHAN[i].RxVal := 0.0;
                                    END_IF;
                                    IF CHAN[i].RxVal > 100.0 THEN
                                        CHAN[i].RxVal := 100.0;
                                    END_IF;
                                    IF CHAN[i].AutoWr THEN
                                        CHAN[i].Value := CHAN[i].RxVal;
                                    END_IF;
                                ELSE
                                    IF LEFT(pay, 4) = 'OPEN' THEN
                                        CHAN[i].Cmd := 4;
                                    ELSIF LEFT(pay, 5) = 'CLOSE' THEN
                                        CHAN[i].Cmd := 5;
                                    ELSIF LEFT(pay, 4) = 'STOP' THEN
                                        CHAN[i].Cmd := 6;
                                    END_IF;
                                END_IF;
                            11: // climate — mode (asp 1) / target temp
                                IF asp = 2 THEN
                                    CHAN[i].RxVal := F_HaStrReal(pay);
                                    IF CHAN[i].MaxV > CHAN[i].MinV THEN
                                        IF CHAN[i].RxVal < CHAN[i].MinV THEN
                                            CHAN[i].RxVal := CHAN[i].MinV;
                                        END_IF;
                                        IF CHAN[i].RxVal > CHAN[i].MaxV THEN
                                            CHAN[i].RxVal := CHAN[i].MaxV;
                                        END_IF;
                                    END_IF;
                                    IF CHAN[i].AutoWr THEN
                                        CHAN[i].Value2 := CHAN[i].RxVal;
                                    END_IF;
                                ELSE
                                    CHAN[i].Cmd := F_HaListIndex(optT, LEFT(pay, 63));
                                    IF CHAN[i].AutoWr THEN
                                        CHAN[i].Txt := LEFT(pay, 63);
                                    END_IF;
                                END_IF;
                            7: // existing HA entity state mirror
                                IF LEFT(pay, 11) = 'unavailable'
                                   OR LEFT(pay, 7) = 'unknown' THEN
                                    // keep the last known value
                                    CHAN[i].RxVal := CHAN[i].RxVal;
                                ELSIF LEFT(pay, 2) = 'ON'
                                      OR LEFT(pay, 2) = 'on'
                                      OR LEFT(pay, 4) = 'true'
                                      OR LEFT(pay, 4) = 'True'
                                      OR LEFT(pay, 4) = 'open'
                                      OR LEFT(pay, 4) = 'Open'
                                      OR LEFT(pay, 1) = '1' THEN
                                    CHAN[i].RxVal := 1.0;
                                    CHAN[i].Value := 1.0;
                                    CHAN[i].BVal := TRUE;
                                ELSIF LEFT(pay, 3) = 'OFF'
                                      OR LEFT(pay, 3) = 'off'
                                      OR LEFT(pay, 5) = 'false'
                                      OR LEFT(pay, 5) = 'False'
                                      OR LEFT(pay, 6) = 'closed'
                                      OR LEFT(pay, 6) = 'Closed'
                                      OR LEFT(pay, 1) = '0' THEN
                                    CHAN[i].RxVal := 0.0;
                                    CHAN[i].Value := 0.0;
                                    CHAN[i].BVal := FALSE;
                                ELSE
                                    CHAN[i].RxVal := F_HaStrReal(pay);
                                    CHAN[i].Value := CHAN[i].RxVal;
                                    CHAN[i].BVal := CHAN[i].RxVal <> 0.0;
                                END_IF;
                        END_CASE;
                    END_IF;
                END_IF;
            END_FOR;
            IF got THEN
                RxCnt := RxCnt + 1;
            END_IF;
            rxN := rxN + 1;
        END_IF;
    END_WHILE;
END_FUNCTION_BLOCK
