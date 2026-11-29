// ha_real_case.st — full e2e against a real dockerised Home Assistant.
// REST write+read on sensor.tplc_e2e, WS push events on sensor.tplc_evt,
// MQTT discovery export of sensor.e2e_temp via the real broker.
// Host/port/token are patched in by ha_docker_e2e.sh (sed @TOK@/@MQPORT@).
// mask %QD0 bits (expect 0x1f):
//   b0 REST write HttpCode 2xx        b3 MQTT bridge Connected
//   b1 REST read back OutValue~42.5   b4 MQTT TxCnt>=4 (discovery+state)
//   b2 WS event OutValue in 42.9..43.2
PROGRAM ha_real_case
VAR
    wr : FB_HaApiEntity;
    rd : FB_HaApiEntity;
    ev : FB_HaApiEntity;
    br : FB_HaBridge;
    st : INT;
    wait : INT;
    s0, s1, s2, s3, s4 : BOOL;
    mask AT %QD0 : UDINT;
END_VAR
    IF st = 0 THEN
        // ---- REST writer: sensor.tplc_e2e = 42.5 with readout attrs ----
        wr.Execute := TRUE;
        wr.Cycle := T#10s;
        wr.Timeout := T#4s;
        wr.Host := '127.0.0.1';
        wr.Port := 8123;
        wr.Token := '@TOK@';
        wr.Entity := 'sensor.tplc_e2e';
        wr.Kind := 0;
        wr.Value := 42.5;
        wr.Unit := 'degC';
        wr.DevCls := 'temperature';
        wr.StatCls := 'measurement';
        wr.Prec := 1;
        // ---- REST reader ----
        rd.Execute := TRUE;
        rd.Cycle := T#500ms;
        rd.Timeout := T#4s;
        rd.Host := '127.0.0.1';
        rd.Port := 8123;
        rd.Token := '@TOK@';
        rd.Entity := 'sensor.tplc_e2e';
        rd.Kind := 0;
        // ---- WS events on the poke entity ----
        ev.Execute := TRUE;
        ev.Events := TRUE;
        ev.Cycle := T#10s;
        ev.Timeout := T#4s;
        ev.Host := '127.0.0.1';
        ev.Port := 8123;
        ev.Token := '@TOK@';
        ev.Entity := 'sensor.tplc_evt';
        ev.Kind := 0;
        // ---- MQTT bridge: export sensor.e2e_temp ----
        br.Execute := TRUE;
        br.CycleTime := 0.05;
        br.Dev := 'tplc_e2e';
        br.Host := '127.0.0.1';
        br.Port := @MQPORT@;
        br.ClientId := 'ha-real-e2e';
        br.ConnectMs := 3000;
        br.Clean := TRUE;
        br.BackoffMin := 500;
        br.BackoffMax := 2000;
        br.HbS := 0;
        br.CHAN[1].En := TRUE;  br.CHAN[1].Kind := 0;
        br.CHAN[1].ObjId := 'e2e_temp';
        br.CHAN[1].Name := 'E2E temp';
        br.CHAN[1].Unit := 'degC';
        br.CHAN[1].DevCls := 'temperature';
        br.CHAN[1].Value := 23.5;
        st := 1;
        wait := 0;
    END_IF;

    // ---- sequence: fire the write once early ----
    IF st = 1 THEN
        wr.Write := TRUE;
        st := 2;
        wait := 0;
    END_IF;
    IF st = 2 THEN
        wait := wait + 1;
        IF wr.Busy OR wr.Done OR wait > 30 THEN st := 3; END_IF;
    END_IF;
    IF st = 3 THEN
        IF wr.ReqCnt >= 1 THEN
            IF wr.HttpCode >= 200 AND wr.HttpCode < 300 THEN s0 := TRUE; END_IF;
            st := 4;
        END_IF;
    END_IF;

    // ---- continuous checks ----
    IF st >= 3 THEN
        IF rd.OutValue > 42.4 AND rd.OutValue < 42.6 THEN s1 := TRUE; END_IF;
    END_IF;
    IF ev.EvtPulse AND ev.OutValue > 42.9 AND ev.OutValue < 43.2 THEN s2 := TRUE; END_IF;
    IF br.Connected THEN s3 := TRUE; END_IF;
    IF br.TxCnt >= 4 THEN s4 := TRUE; END_IF;

    mask := 0;
    IF s0 THEN mask := mask + 1; END_IF;
    IF s1 THEN mask := mask + 2; END_IF;
    IF s2 THEN mask := mask + 4; END_IF;
    IF s3 THEN mask := mask + 8; END_IF;
    IF s4 THEN mask := mask + 16; END_IF;

    wr();
    rd();
    ev();
    br();
END_PROGRAM
