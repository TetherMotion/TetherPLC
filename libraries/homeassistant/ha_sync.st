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
    Execute : BOOL;
    CycleTime : LREAL;       // MQTT scan time (s)
    // ---- MQTT link ----
    Dev : STRING[31];
    Host : STRING[63];
    Port : UDINT;
    User : STRING[63];
    Pass : STRING[127];
    MqttVer : UDINT;
    Transport : UDINT;       // 0 auto,1 tcp,2 ssl,3 ws,4 wss
    UseTls : BOOL;
    TlsInsecure : BOOL;
    HbS : UDINT;
    // ---- REST link ----
    HaHost : STRING[63];
    HaPort : UDINT;          // 0 -> 8123
    HaToken : STRING[255];
    HaCycle : TIME;          // poll period (0 -> 1 s)
    // ---- entity ----
    En : BOOL;
    Kind : UDINT;            // 0..7
    ObjId : STRING[31];
    EntityId : STRING[63];   // domain.object_id (REST path)
    Topic : STRING[127];     // kind 7 statestream topic (MQTT)
    Name : STRING[31];
    Unit : STRING[15];
    DevCls : STRING[31];
    StatCls : STRING[31];
    Icon : STRING[31];
    Prec : DINT;             // suggested_display_precision; <0 omit
    MinV : LREAL;
    MaxV : LREAL;
    StepV : LREAL;
    // ---- values / requests ----
    Value : LREAL;
    BVal : BOOL;
    Txt : STRING[63];
    Read : BOOL;             // force an immediate read
    Write : BOOL;            // force a state write (readout)
    Command : BOOL;          // send a service command
    Link : UDINT;            // 0 auto, 1 mqtt, 2 api
END_VAR
VAR_OUTPUT
    Connected : BOOL;
    Active : UDINT;          // 1 = mqtt, 2 = api
    Err : BOOL;
    ErrId : UDINT;
    OutValue : LREAL;
    OutBVal : BOOL;
    OutTxt : STRING[63];
    StateTxt : STRING[127];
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
    mq.Value := Value;
    mq.BVal := BVal;
    mq.Txt := Txt;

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
        OutBVal := mq.OutBVal;
        OutTxt := mq.OutTxt;
        StateTxt := '';
    ELSE
        Connected := api.Connected;
        Err := api.Err;
        ErrId := api.ErrId;
        OutValue := api.OutValue;
        OutBVal := api.OutBVal;
        OutTxt := api.OutTxt;
        StateTxt := api.StateTxt;
    END_IF;
END_FUNCTION_BLOCK
