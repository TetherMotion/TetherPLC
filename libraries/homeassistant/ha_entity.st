// ha_entity.st — FB_HaEntity: a single Home Assistant entity as one
// easy-to-wire FBD block.  Wraps FB_HaBridge with exactly one channel
// so EVERY option is an input pin — no member-array configuration.
// For many entities on one MQTT connection use FB_HaBridge directly
// (one FB_Mqtt connection per entity here).
//
// Entity kinds (Kind pin):
//   0 sensor        PLC->HA   Value published to state topic
//   1 binary_sensor PLC->HA   BVal published ON/OFF
//   2 switch        both      BVal published; HA cmd -> Cmd/RxVal,
//                             AutoWr latches BVal
//   3 number        both      Value published; HA cmd -> RxVal
//                             (clamped MinV..MaxV), AutoWr latches
//   4 button        HA->PLC   cmd topic -> Event pulse
//   5 text          both      Txt published; cmd -> RxTxt,
//                             AutoWr latches Txt
//   6 event         HA->PLC   ObjId subscribed as topic; any msg ->
//                             Event pulse + RxTxt
//   7 ha_state      HA->PLC   mirrors an existing HA entity: subscribes
//                             Topic (e.g. homeassistant/sensor/x/state)
//                             into OutValue/OutBVal/OutTxt; no discovery
//
// Value pins are "desired value" inputs: copied into the entity only
// when they change, so HA AutoWr commands are not overwritten.
// ForceWr forces a pin->entity copy (breaks an AutoWr latch).
// OutValue/OutBVal/OutTxt always show the entity's actual state.

FUNCTION_BLOCK FB_HaEntity
VAR_INPUT
    // ---- link / bridge ----
    Execute : BOOL;          // run enable — the entity only communicates while TRUE
    CycleTime : LREAL;       // scan period hint in seconds (pacing for reconnects/publish)
    Dev : STRING[31];        // HA device name — entities group under it in the HA UI
    Host : STRING[63];       // MQTT broker host (host[:port] for websocket transports)
    Port : UDINT;            // broker port (1883 tcp, 8883 ssl, 80/443 ws/wss)
    User : STRING[63];       // broker username — empty for anonymous
    Pass : STRING[127];      // broker password or access token
    ClientId : STRING[63];   // MQTT client id — empty = auto-generated
    ConnectMs : UDINT;       // connect timeout in milliseconds
    MqttVer : UDINT;         // MQTT protocol version: 3 = 3.1, 4 = 3.1.1, 5 = 5.0
    Transport : UDINT;       // 0 auto,1 tcp,2 ssl,3 ws,4 wss
    KeepAlive : UDINT;       // keepalive seconds — broker drops silent clients after 1.5x
    Clean : BOOL;            // clean session — TRUE discards queued broker state on connect
    UseTls : BOOL;           // TLS-encrypt the connection
    TlsInsecure : BOOL;      // skip certificate verification (testing only!)
    TlsCaFile : STRING[63];  // CA certificate path for broker verification
    TlsCertFile : STRING[63];// client certificate path (mutual TLS)
    TlsKeyFile : STRING[63]; // client private key path (mutual TLS)
    WillTopic : STRING[127]; // MQTT last-will topic — empty = none
    WillMsg : STRING[127];   // last-will payload
    WillQoS : UDINT;         // last-will QoS 0/1/2
    WillRetain : BOOL;       // retain the last-will message
    BackoffMin : UDINT;      // reconnect backoff lower bound in seconds
    BackoffMax : UDINT;      // reconnect backoff upper bound in seconds
    HbS : UDINT;             // heartbeat seconds — re-publish state periodically, 0 = on change only
    // ---- entity ----
    En : BOOL;               // enable this entity — FALSE = no discovery, no publish/subscribe
    Kind : UDINT;            // 0..7 per header
    ObjId : STRING[31];      // entity object id (HA unique_id part)
    Topic : STRING[127];     // kind 7: state topic to mirror
    Name : STRING[31];       // display name in HA — empty = ObjId
    Unit : STRING[15];       // unit of measurement (degC, W, %) — HA validates it against DevCls
    DevCls : STRING[31];     // HA device_class (temperature, ...)
    StatCls : STRING[31];    // HA state_class (measurement, ...)
    Icon : STRING[31];       // mdi icon
    EntCat : STRING[15];     // entity_category (diagnostic/config)
    Prec : DINT;             // suggested_display_precision; <0 omit
    MinV : LREAL;            // number lower bound (kind 3)
    MaxV : LREAL;            // number upper bound (kind 3)
    StepV : LREAL;           // number step granularity (kind 3)
    AutoWr : BOOL;           // HA cmd latches into published value
    ForceWr : BOOL;          // TRUE this scan = copy pins unconditionally
    Value : LREAL;           // DESIRED analog value PLC->HA (kinds 0,3) — copied on change only, so HA-side commands are not overwritten
    BVal : BOOL;             // DESIRED bool state PLC->HA (kinds 1,2) — copied on change only; read OutBVal for the actual state
    Txt : STRING[63];        // DESIRED text PLC->HA (kind 5) — copied on change only
END_VAR
VAR_OUTPUT
    // ---- bridge status ----
    Connected : BOOL;        // TRUE while the broker connection is up
    Err : BOOL;              // TRUE when the last operation failed
    ErrId : UDINT;           // error code of the last failure, 0 = none
    State : DINT;            // link state machine (0 idle, 1 connecting, 2 connected, ...)
    TxCnt : UDINT;           // published message counter
    RxCnt : UDINT;           // received message counter
    // ---- entity state (actual, incl. AutoWr'd commands) ----
    OutValue : LREAL;        // ACTUAL analog value as HA knows it, incl. commands from the HA UI — wire this for HA->PLC inputs
    OutBVal : BOOL;          // ACTUAL bool state as HA knows it — can differ from BVal when someone toggles the entity in HA; wire this for HA->PLC inputs
    OutTxt : STRING[63];     // ACTUAL text as HA knows it, incl. HA-side commands
    // ---- received commands ----
    HasMsg : BOOL;           // TRUE in the scan a command/message arrives
    MsgCnt : UDINT;          // received command counter
    Cmd : DINT;              // switch: 1 ON 2 OFF 3 TOGGLE
    RxVal : LREAL;           // numeric value of the last HA command (kind 3)
    RxTxt : STRING[63];      // text payload of the last HA command/event (kinds 5,6)
    Event : BOOL;            // button/event pulse
END_VAR
VAR
    br : FB_HaBridge;
    pv : LREAL;
    pb : BOOL;
    pt : STRING[63];
END_VAR
    // ---- desired-value pins -> channel (change-detected) ----
    IF ForceWr OR Value <> pv THEN
        br.CHAN[1].Value := Value;
        pv := Value;
    END_IF;
    IF ForceWr OR BVal <> pb THEN
        br.CHAN[1].BVal := BVal;
        pb := BVal;
    END_IF;
    IF ForceWr OR Txt <> pt THEN
        br.CHAN[1].Txt := Txt;
        pt := Txt;
    END_IF;
    // ---- static entity config ----
    br.CHAN[1].En := En;
    br.CHAN[1].Kind := Kind;
    br.CHAN[1].ObjId := ObjId;
    br.CHAN[1].Topic := Topic;
    br.CHAN[1].Name := Name;
    br.CHAN[1].Unit := Unit;
    br.CHAN[1].DevCls := DevCls;
    br.CHAN[1].StatCls := StatCls;
    br.CHAN[1].Icon := Icon;
    br.CHAN[1].EntCat := EntCat;
    br.CHAN[1].Prec := Prec;
    br.CHAN[1].MinV := MinV;
    br.CHAN[1].MaxV := MaxV;
    br.CHAN[1].StepV := StepV;
    br.CHAN[1].AutoWr := AutoWr;
    // ---- run the bridge ----
    br.Execute := Execute;
    br.CycleTime := CycleTime;
    br.Dev := Dev;
    br.Host := Host;
    br.Port := Port;
    br.User := User;
    br.Pass := Pass;
    br.ClientId := ClientId;
    br.ConnectMs := ConnectMs;
    br.MqttVer := MqttVer;
    br.Transport := Transport;
    br.KeepAlive := KeepAlive;
    br.Clean := Clean;
    br.UseTls := UseTls;
    br.TlsInsecure := TlsInsecure;
    br.TlsCaFile := TlsCaFile;
    br.TlsCertFile := TlsCertFile;
    br.TlsKeyFile := TlsKeyFile;
    br.WillTopic := WillTopic;
    br.WillMsg := WillMsg;
    br.WillQoS := WillQoS;
    br.WillRetain := WillRetain;
    br.BackoffMin := BackoffMin;
    br.BackoffMax := BackoffMax;
    br.HbS := HbS;
    br();
    // ---- outputs ----
    Connected := br.Connected;
    Err := br.Err;
    ErrId := br.ErrId;
    State := br.State;
    TxCnt := br.TxCnt;
    RxCnt := br.RxCnt;
    OutValue := br.CHAN[1].Value;
    OutBVal := br.CHAN[1].BVal;
    OutTxt := br.CHAN[1].Txt;
    HasMsg := br.CHAN[1].HasMsg;
    MsgCnt := br.CHAN[1].MsgCnt;
    Cmd := br.CHAN[1].Cmd;
    RxVal := br.CHAN[1].RxVal;
    RxTxt := br.CHAN[1].RxTxt;
    Event := br.CHAN[1].Event;
END_FUNCTION_BLOCK
