// ha_sync.st — Home Assistant dual-transport entity block.
//
// FB_HaSync runs the MQTT entity (FB_HaEntity: discovery + statestream)
// and the REST entity (FB_HaApiEntity) behind one pin set and picks a
// transport at runtime:
//
//   Link = 0  auto  — MQTT while connected, API otherwise
//   Link = 1  mqtt  — MQTT only (creation + push + command/event)
//   Link = 2  api   — REST only (http://; read + command + state write)
//
// Auto keeps the API block idle while MQTT is up, so a healthy broker
// costs nothing extra; a broker outage falls through to REST within one
// scan.  Entity *creation* is always MQTT discovery — HA has no REST
// endpoint for registry entities.  The API path reads/writes state and
// calls services for entities that already exist.
//
// Both-direction semantics: <name> is the desired PLC value and
// <name>_STATE is the actual entity state, on either transport.
FUNCTION_BLOCK FB_HaSync
VAR_INPUT
    Execute : BOOL; // run enable — the entity syncs only while TRUE
    CycleTime : LREAL;       // MQTT scan time (s)
    // ---- MQTT link ----
    Dev : STRING[31]; // HA device name for MQTT discovery grouping
    Host : STRING[63]; // broker host — ws/wss may append a '/path' suffix (default /mqtt)
    Port : UDINT; // broker port — 0 = scheme default (1883 tcp, 8883 ssl)
    User : STRING[63]; // broker username — empty = anonymous
    Pass : STRING[127]; // broker password or access token
    MqttVer : UDINT; // MQTT protocol version: 3 = 3.1.1, 5 = MQTT 5
    Transport : UDINT;       // 0 auto,1 tcp,2 ssl,3 ws,4 wss
    UseTls : BOOL; // TLS-encrypt the connection
    TlsInsecure : BOOL; // skip certificate verification (testing only!)
    HbS : UDINT; // heartbeat seconds — re-publish state periodically, 0 = on change only
    // ---- REST link ----
    HaHost : STRING[63]; // Home Assistant server host for the REST fallback link
    HaPort : UDINT;          // 0 -> 8123
    HaToken : STRING[255]; // long-lived access token for the REST fallback link
    HaCycle : TIME;          // poll period (0 -> 1 s)
    // ---- entity ----
    En : BOOL; // enable the entity — FALSE = no discovery, no sync
    Kind : UDINT;            // 0..11 — the REST fallback maps every kind:
                             // 8-11 become real service calls with data
                             // (select/light/cover/climate); climate mode
                             // writes stay MQTT-only (no pulse carries them)
    ObjId : STRING[31]; // entity object id for MQTT discovery/state topics
    EntityId : STRING[63];   // domain.object_id (REST path)
    Topic : STRING[127];     // kind 7 statestream topic (MQTT)
    Name : STRING[31]; // display name in HA — empty = ObjId
    Unit : STRING[15]; // unit of measurement — HA validates it against DevCls
    DevCls : STRING[31];     // HA device_class attribute (temperature, ...)
    StatCls : STRING[31];    // HA state_class attribute (measurement, ...)
    Icon : STRING[31];       // mdi icon attribute
    Prec : DINT;             // suggested_display_precision; <0 omit
    MinV : LREAL; // number lower bound (kind 3); climate min_temp (kind 11)
    MaxV : LREAL; // number upper bound (kind 3); climate max_temp (kind 11)
    StepV : LREAL; // number step granularity (kind 3); climate temp_step (kind 11)
    Opts : STRING[127];      // kind 8 select options / kind 11 hvac modes (comma-separated)
    TempUnit : STRING[2];    // kind 11: 'C' or 'F' — HA temperature_unit (MQTT discovery only; REST entities adopt the existing unit)
    AutoWr : BOOL;           // HA cmd latches into published value (MQTT path)
    // ---- values / requests ----
    Value : LREAL; // desired analog value PLC->HA — copied on change only
    Value2 : LREAL;          // desired target temperature PLC->HA (kind 11) — copied on change only
    BVal : BOOL; // desired bool state PLC->HA — copied on change only; read OutBVal for the actual state
    Txt : STRING[63]; // desired text PLC->HA — copied on change only
    Read : BOOL;             // force an immediate read
    Write : BOOL;            // force a state write (readout)
    Command : BOOL;          // send a service command
    Link : UDINT;            // 0 auto, 1 mqtt, 2 api
END_VAR
VAR_OUTPUT
    Connected : BOOL; // TRUE while the broker connection is up
    Active : UDINT;          // 1 = mqtt, 2 = api
    Err : BOOL; // TRUE when the last operation failed
    ErrId : UDINT; // error code of the last failure — 0 = none
    OutValue : LREAL; // actual analog value as HA knows it — wire this for HA->PLC inputs
    OutValue2 : LREAL;       // actual target temperature as HA knows it (kind 11, MQTT path)
    OutBVal : BOOL; // actual bool state as HA knows it — can differ from BVal after HA-side changes; wire this for HA->PLC inputs
    OutTxt : STRING[63]; // actual text state as HA knows it
    StateTxt : STRING[127]; // raw HA state string
END_VAR
VAR
    mq : FB_HaEntity;
    api : FB_HaApiEntity;
    useMqtt : BOOL;
    wantWrite : BOOL;
    init : BOOL;
    lastV : LREAL;
    lastB : BOOL;
    lastT : STRING[63];
END_VAR
    // ---- MQTT entity ----
    mq.Execute := Execute AND (Link = 0 OR Link = 1);
    mq.CycleTime := CycleTime;
    mq.Dev := Dev;
    mq.Host := Host;
    mq.Port := Port;
    mq.User := User;
    mq.Pass := Pass;
    mq.MqttVer := MqttVer;
    mq.Transport := Transport;
    mq.UseTls := UseTls;
    mq.TlsInsecure := TlsInsecure;
    mq.HbS := HbS;
    mq.En := En;
    mq.Kind := Kind;
    mq.ObjId := ObjId;
    mq.Topic := Topic;
    mq.Name := Name;
    mq.Unit := Unit;
    mq.DevCls := DevCls;
    mq.MinV := MinV;
    mq.MaxV := MaxV;
    mq.StepV := StepV;
    mq.Opts := Opts;
    mq.TempUnit := TempUnit;
    mq.Value := Value;
    mq.Value2 := Value2;
    mq.BVal := BVal;
    mq.Txt := Txt;
    mq.AutoWr := AutoWr;

    // ---- REST entity ----
    api.Execute := Execute AND (Link = 2 OR (Link = 0 AND NOT mq.Connected));
    api.Cycle := HaCycle;
    api.Host := HaHost;
    api.Port := HaPort;
    api.Token := HaToken;
    api.Entity := EntityId;
    api.Kind := Kind;
    api.Unit := Unit;
    api.DevCls := DevCls;
    api.StatCls := StatCls;
    api.Icon := Icon;
    api.Prec := Prec;
    api.Value := Value;
    api.Value2 := Value2;
    api.BVal := BVal;
    api.Txt := Txt;

    // ---- choose transport ----
    IF Link = 1 THEN
        useMqtt := TRUE;
    ELSIF Link = 0 AND mq.Connected THEN
        useMqtt := TRUE;
    ELSE
        useMqtt := FALSE;
    END_IF;

    // ---- change-detected state write on the API path ----
    wantWrite := Write;
    IF NOT init THEN
        lastV := Value;
        lastB := BVal;
        lastT := Txt;
        init := TRUE;
    ELSE
        IF NOT useMqtt AND (Kind <= 3 OR Kind = 5) THEN
            IF Value <> lastV OR BVal <> lastB OR Txt <> lastT THEN
                wantWrite := TRUE;
            END_IF;
        END_IF;
        lastV := Value;
        lastB := BVal;
        lastT := Txt;
    END_IF;

    api.Read := Read AND NOT useMqtt;
    api.Write := wantWrite AND NOT useMqtt;
    api.Command := Command AND NOT useMqtt;

    mq();
    api();

    // ---- outputs ----
    Active := 2;
    IF useMqtt THEN Active := 1; END_IF;
    IF useMqtt THEN
        Connected := mq.Connected;
        Err := mq.Err;
        ErrId := mq.ErrId;
        OutValue := mq.OutValue;
        OutValue2 := mq.OutValue2;
        OutBVal := mq.OutBVal;
        OutTxt := mq.OutTxt;
        StateTxt := '';
    ELSE
        Connected := api.Connected;
        Err := api.Err;
        ErrId := api.ErrId;
        OutValue := api.OutValue;
        OutValue2 := api.OutValue2;
        OutBVal := api.OutBVal;
        OutTxt := api.OutTxt;
        StateTxt := api.StateTxt;
    END_IF;
END_FUNCTION_BLOCK
