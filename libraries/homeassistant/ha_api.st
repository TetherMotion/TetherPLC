// ha_api.st — Home Assistant REST transport (http://).
//
// FB_HaApiEntity is the API-side counterpart of FB_HaEntity: it reads
// an entity's state with `GET /api/states/<entity>`, commands it with
// `POST /api/services/<domain>/<service>`, and can mirror a PLC value
// into HA with `POST /api/states/<entity>` (readout/display fallback).
// The exchange is nonblocking (one bounded step per scan) and lives in
// the FB_HaApi builtin over the tplc-net service.
//
// Limitations, by design:
//   - http:// only. Use the MQTT path (or a TLS proxy) for https://.
//   - HA REST has no push/event stream: button/event *inbound* pulses
//     still need MQTT statestream. Reads are polled at CYCLE.
//   - `POST /api/states/<entity>` creates/updates a state object, not
//     a registry entity; it disappears on HA restart. Creating real
//     entities is MQTT discovery's job (FB_HaEntity/FB_HaBridge).
//
// Use FB_HaSync for automatic MQTT-first / API-fallback behaviour.

// ---- string helpers (names kept distinct from ha_bridge.st) ----

// LREAL -> "123.456" (3 decimals, no exponent)
FUNCTION F_HaApiRealStr : STRING[24]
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
    s := '';
    IF ip = 0 THEN
        s := '0';
    ELSE
        WHILE ip > 0 DO
            s := CONCAT(MID(digs, 1, (ip MOD 10) + 1), s);
            ip := ip / 10;
        END_WHILE;
    END_IF;
    d1 := frac / 100;
    d2 := (frac MOD 100) / 10;
    d3 := frac MOD 10;
    s := CONCAT(s, '.');
    s := CONCAT(s, MID(digs, 1, d1 + 1));
    s := CONCAT(s, MID(digs, 1, d2 + 1));
    s := CONCAT(s, MID(digs, 1, d3 + 1));
    IF neg THEN s := CONCAT('-', s); END_IF;
    F_HaApiRealStr := s;
END_FUNCTION

// DINT -> decimal string
FUNCTION F_HaApiIntStr : STRING[16]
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
    F_HaApiIntStr := s;
END_FUNCTION

// string -> JSON string literal (double quotes escaped)
FUNCTION F_HaApiJsonStr : STRING[130]
VAR_INPUT
    s : STRING[63]; // string to escape for embedding in JSON
END_VAR
VAR
    i : DINT;
    c : STRING[1];
    o : STRING[130];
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
    F_HaApiJsonStr := o;
END_FUNCTION

// append `"key":"val"` to a JSON attribute fragment
FUNCTION F_HaApiAttrStr : STRING[255]
VAR_INPUT
    acc : STRING[255]; // accumulated attributes JSON fragment the pair is appended to
    key : STRING[31]; // attribute name
    val : STRING[31]; // attribute value
END_VAR
VAR
    o : STRING[255];
    i : DINT;
    c : STRING[1];
END_VAR
    o := acc;
    IF LEN(val) = 0 THEN
        F_HaApiAttrStr := o;
        RETURN;
    END_IF;
    IF LEN(o) > 0 THEN o := CONCAT(o, ','); END_IF;
    o := CONCAT(o, '"');
    o := CONCAT(o, key);
    o := CONCAT(o, '":"');
    FOR i := 1 TO LEN(val) DO
        c := MID(val, 1, i);
        IF c = '"' THEN
            o := CONCAT(o, '\"');
        ELSIF c = '\' THEN
            o := CONCAT(o, '\\');
        ELSE
            o := CONCAT(o, c);
        END_IF;
    END_FOR;
    o := CONCAT(o, '"');
    F_HaApiAttrStr := o;
END_FUNCTION

// append `"key":<n>` (n < 0 = omit)
FUNCTION F_HaApiAttrNum : STRING[255]
VAR_INPUT
    acc : STRING[255]; // accumulated attributes JSON fragment the pair is appended to
    key : STRING[31]; // attribute name
    val : DINT; // attribute value
END_VAR
VAR
    o : STRING[255];
END_VAR
    o := acc;
    IF val < 0 THEN
        F_HaApiAttrNum := o;
        RETURN;
    END_IF;
    IF LEN(o) > 0 THEN o := CONCAT(o, ','); END_IF;
    o := CONCAT(o, '"');
    o := CONCAT(o, key);
    o := CONCAT(o, '":');
    o := CONCAT(o, F_HaApiIntStr(val));
    F_HaApiAttrNum := o;
END_FUNCTION

// ======================= FB_HaApiEntity ============================
FUNCTION_BLOCK FB_HaApiEntity
VAR_INPUT
    Execute : BOOL; // run enable — polls and commands only run while TRUE
    Cycle : TIME;            // read poll period (0 -> 1 s)
    Timeout : TIME;          // per-exchange deadline (0 -> 5 s)
    Host : STRING[63]; // Home Assistant server host — http://host:port,
                       // or carry a scheme (https://host) for TLS
    Port : UDINT;            // 0 -> 8123
    Token : STRING[255];     // long-lived access token
    Entity : STRING[63];     // domain.object_id
    Kind : UDINT;            // 0..11, same vocabulary as FB_HaEntity —
                             // kinds 8-11 issue real service calls with
                             // data (option/brightness_pct/position/
                             // temperature); their Write pulse is a
                             // command, not a state write
    Domain : STRING[31];     // command domain override ('' = entity prefix)
    Service : STRING[31];    // command service override ('' = from Kind)
    // ---- desired values (PLC -> HA) ----
    Value : LREAL; // desired analog value — written by Write/Command
    Value2 : LREAL;         // desired target temperature (kind 11 climate)
    BVal : BOOL; // desired bool state — written by Write/Command (TRUE = on)
    Txt : STRING[63]; // desired text/state string — written by Write/Command
    // ---- request pulses ----
    Read : BOOL;             // rising edge: force an immediate GET
    Write : BOOL;            // rising edge: POST /api/states (readout)
    Command : BOOL;          // rising edge: POST /api/services
    Events : BOOL;           // level: /api/websocket state_changed subscription
    // ---- readout metadata (attributes on Write) ----
    Unit : STRING[15]; // unit_of_measurement attribute attached to written states
    DevCls : STRING[31]; // device_class attribute attached to written states
    StatCls : STRING[31]; // state_class attribute attached to written states
    Icon : STRING[31]; // mdi icon attribute attached to written states
    Prec : DINT;             // suggested_display_precision; <0 = omit
END_VAR
VAR_OUTPUT
    Connected : BOOL;        // last exchange 2xx
    Busy : BOOL; // TRUE while an HTTP exchange is in flight
    Done : BOOL; // one-scan pulse when an exchange completes
    Err : BOOL; // TRUE when the last exchange failed
    ErrId : UDINT; // error code of the last failure — 0 = none
    HttpCode : DINT; // HTTP status of the last response (200/201 = ok)
    OutValue : LREAL; // numeric parse of the current HA state — wire this for HA->PLC inputs
    OutValue2 : LREAL;        // climate target temperature from attributes.temperature (kind 11)
    OutBVal : BOOL; // bool parse of the current HA state (on/true -> TRUE) — wire this for HA->PLC inputs
    OutTxt : STRING[63]; // current HA state string (truncated to 63 chars)
    StateTxt : STRING[127];  // raw HA state string
    ReqCnt : UDINT;          // completed exchanges (read + command + write)
    EvtPulse : BOOL;         // one-scan pulse: event-driven state update
    EvtCnt : UDINT;          // state_changed events seen for this entity
END_VAR
VAR
    api : FB_HaApi;
    evs : FB_HaApi;
    dom : STRING[31];
    svc : STRING[31];
    vj : STRING[63];
    attrs : STRING[255];
    sdata : STRING[255]; // service-call data fragment (kinds 8-11)
    pulse : BOOL;
    pCmd : BOOL;
    pWrite : BOOL;
    pRead : BOOL;
    cmdPrev : BOOL;
    wrPrev : BOOL;
    rdPrev : BOOL;
    p : DINT;
    donePrev : BOOL;
END_VAR
    // ---- request latches (one exchange at a time) ----
    IF Command AND NOT cmdPrev THEN pCmd := TRUE; END_IF;
    IF Write AND NOT wrPrev THEN pWrite := TRUE; END_IF;
    IF Read AND NOT rdPrev THEN pRead := TRUE; END_IF;
    cmdPrev := Command;
    wrPrev := Write;
    rdPrev := Read;

    // ---- static link config ----
    api.HOST := Host;
    IF Port > 0 THEN api.PORT := Port; ELSE api.PORT := 8123; END_IF;
    api.TOKEN := Token;
    api.ENTITY := Entity;
    api.CYCLE := Cycle;
    api.TIMEOUT := Timeout;

    // ---- domain/service/value defaults ----
    dom := Domain;
    IF LEN(dom) = 0 THEN
        p := FIND(Entity, '.');
        IF p > 1 THEN
            dom := MID(Entity, p - 1, 1);
        ELSE
            dom := 'homeassistant';
        END_IF;
    END_IF;
    svc := Service;
    IF LEN(svc) = 0 THEN
        IF Kind = 2 THEN
            IF dom = 'cover' THEN
                IF BVal THEN svc := 'open_cover'; ELSE svc := 'close_cover'; END_IF;
            ELSIF dom = 'lock' THEN
                IF BVal THEN svc := 'lock'; ELSE svc := 'unlock'; END_IF;
            ELSE
                IF BVal THEN svc := 'turn_on'; ELSE svc := 'turn_off'; END_IF;
            END_IF;
        ELSIF Kind = 3 THEN
            svc := 'set_value';
        ELSIF Kind = 4 THEN
            svc := 'press';
        ELSIF Kind = 5 THEN
            svc := 'set_value';
        ELSIF Kind = 8 THEN
            svc := 'select';
        ELSIF Kind = 9 THEN
            IF BVal THEN svc := 'turn_on'; ELSE svc := 'turn_off'; END_IF;
        ELSIF Kind = 10 THEN
            svc := 'set_cover_position';
        ELSIF Kind = 11 THEN
            svc := 'set_temperature';
        END_IF;
    END_IF;

    // ---- service-call data for the control kinds (kinds 8-11) ----
    // HA services need parameters a bare entity_id cannot carry; the
    // fragment lands in the request body next to entity_id.
    sdata := '';
    IF Kind = 8 THEN
        sdata := '"option":';
        sdata := CONCAT(sdata, F_HaApiJsonStr(Txt));
    ELSIF Kind = 9 THEN
        IF BVal THEN
            sdata := '"brightness_pct":';
            sdata := CONCAT(sdata, F_HaApiIntStr(LREAL_TO_DINT(Value + 0.5)));
        END_IF;
    ELSIF Kind = 10 THEN
        sdata := '"position":';
        sdata := CONCAT(sdata, F_HaApiIntStr(LREAL_TO_DINT(Value + 0.5)));
    ELSIF Kind = 11 THEN
        sdata := '"temperature":';
        sdata := CONCAT(sdata, F_HaApiRealStr(Value2));
    END_IF;

    IF Kind = 0 OR Kind = 3 THEN
        vj := F_HaApiRealStr(Value);
    ELSIF Kind = 1 OR Kind = 2 THEN
        IF BVal THEN vj := '"ON"'; ELSE vj := '"OFF"'; END_IF;
    ELSIF Kind = 5 THEN
        vj := F_HaApiJsonStr(Txt);
    ELSE
        vj := '';
    END_IF;

    // ---- readout attributes ----
    attrs := '';
    attrs := F_HaApiAttrStr(attrs, 'unit_of_measurement', Unit);
    attrs := F_HaApiAttrStr(attrs, 'device_class', DevCls);
    attrs := F_HaApiAttrStr(attrs, 'state_class', StatCls);
    attrs := F_HaApiAttrStr(attrs, 'icon', Icon);
    attrs := F_HaApiAttrNum(attrs, 'suggested_display_precision', Prec);

    // ---- drive the exchange (never switch OP while BUSY) ----
    pulse := FALSE;
    IF Execute AND NOT api.BUSY THEN
        IF pCmd THEN
            api.OP := 2;
            api.DOMAIN := dom;
            api.SERVICE := svc;
            api.VALJSON := vj;
            api.ATTRS := sdata;
            api.EXEC := TRUE;
            pulse := TRUE;
            pCmd := FALSE;
        ELSIF pWrite AND Kind >= 8 THEN
            // control kinds: "write" means the HA service call — a
            // state write cannot carry option/brightness/position/
            // temperature and would not fire automations anyway
            api.OP := 2;
            api.DOMAIN := dom;
            api.SERVICE := svc;
            api.VALJSON := '';
            api.ATTRS := sdata;
            api.EXEC := TRUE;
            pulse := TRUE;
            pWrite := FALSE;
        ELSIF pWrite THEN
            api.OP := 3;
            api.DOMAIN := dom;
            api.SERVICE := '';
            api.VALJSON := vj;
            api.ATTRS := attrs;
            api.EXEC := TRUE;
            pulse := TRUE;
            pWrite := FALSE;
        ELSE
            api.OP := 1;
            api.DOMAIN := '';
            api.SERVICE := '';
            api.VALJSON := '';
            api.ATTRS := '';
            IF pRead THEN
                api.EXEC := TRUE;
                pulse := TRUE;
                pRead := FALSE;
            ELSE
                api.EXEC := FALSE;
            END_IF;
        END_IF;
    END_IF;
    IF NOT pulse THEN api.EXEC := FALSE; END_IF;
    api();

    // ---- optional websocket event subscription (own connection) ----
    EvtPulse := FALSE;
    IF Events THEN
        evs.OP := 5;
        evs.EXEC := TRUE;
        evs.HOST := Host;
        IF Port > 0 THEN evs.PORT := Port; ELSE evs.PORT := 8123; END_IF;
        evs.TOKEN := Token;
        evs.ENTITY := Entity;
        evs.TIMEOUT := Timeout;
    ELSE
        evs.EXEC := FALSE;
    END_IF;
    evs();
    IF Events AND evs.EVENT THEN
        IF evs.RXENTITY = Entity THEN
            EvtCnt := EvtCnt + 1;
            EvtPulse := TRUE;
            OutValue := evs.OUTVALUE;
            OutValue2 := evs.OUTVALUE2;
            OutBVal := evs.OUTBVAL;
            OutTxt := evs.OUTTXT;
            StateTxt := evs.STATE;
        END_IF;
    END_IF;

    // ---- outputs ----
    Busy := api.BUSY;
    Done := api.DONE;
    Err := api.ERRID <> 0;
    ErrId := api.ERRID;
    HttpCode := api.HTTPCODE;
    Connected := (api.ERRID = 0 AND api.HTTPCODE >= 200 AND api.HTTPCODE < 300) OR (Events AND evs.HTTPCODE = 101);
    IF NOT (Events AND evs.HTTPCODE = 101) THEN
        OutValue := api.OUTVALUE;
        OutValue2 := api.OUTVALUE2;
        OutBVal := api.OUTBVAL;
        OutTxt := api.OUTTXT;
        StateTxt := api.STATE;
    END_IF;
    IF api.DONE AND NOT donePrev THEN ReqCnt := ReqCnt + 1; END_IF;
    donePrev := api.DONE;
END_FUNCTION_BLOCK
