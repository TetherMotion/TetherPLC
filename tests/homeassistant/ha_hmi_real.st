// ha_hmi_real.st — MQTT discovery of the composite HMI kinds (select,
// light, cover, climate) against a REAL dockerised Home Assistant.
// The bridge only needs to stay connected and publish/subscribe;
// ha_docker_e2e.sh verifies entity creation and command roundtrips
// externally via the REST API + mosquitto_pub.
// @MQPORT@ is patched in by ha_docker_e2e.sh.
PROGRAM ha_hmi_real
VAR
    br : FB_HaBridge;
    mask AT %QD0 : UDINT;
    init : BOOL;
END_VAR
    // channel config runs ONCE — CHAN live fields (Txt/Value/BVal)
    // are written back by the bridge's AutoWr command path, so
    // re-assigning them every scan would stomp received commands.
    IF NOT init THEN
    init := TRUE;
    br.Execute := TRUE;
    br.CycleTime := 0.05;
    br.Dev := 'tplc_hmi';
    br.Host := '127.0.0.1';
    br.Port := @MQPORT@;
    br.ClientId := 'ha-hmi-real';
    br.ConnectMs := 3000;
    br.Clean := TRUE;
    br.BackoffMin := 500;
    br.BackoffMax := 2000;
    br.HbS := 0;
    // ch1 select — cmd tether/tplc_hmi/e2e_mode/set
    br.CHAN[1].En := TRUE;  br.CHAN[1].Kind := 8;
    br.CHAN[1].ObjId := 'e2e_mode';
    br.CHAN[1].Name := 'E2E mode';
    br.CHAN[1].Opts := 'off,auto,manual';
    br.CHAN[1].AutoWr := TRUE;
    br.CHAN[1].Txt := 'off';
    // ch2 light — cmd .../set (ON/OFF) + .../br/set (0..100)
    br.CHAN[2].En := TRUE;  br.CHAN[2].Kind := 9;
    br.CHAN[2].ObjId := 'e2e_lamp';
    br.CHAN[2].Name := 'E2E lamp';
    br.CHAN[2].AutoWr := TRUE;
    br.CHAN[2].BVal := FALSE;
    br.CHAN[2].Value := 0.0;
    // ch3 cover — cmd .../set (OPEN/CLOSE/STOP) + .../pos/set (0..100)
    br.CHAN[3].En := TRUE;  br.CHAN[3].Kind := 10;
    br.CHAN[3].ObjId := 'e2e_shutter';
    br.CHAN[3].Name := 'E2E shutter';
    br.CHAN[3].AutoWr := TRUE;
    br.CHAN[3].Value := 0.0;
    // ch4 climate — tt/set + m/set; Value=current temp, Value2=target
    br.CHAN[4].En := TRUE;  br.CHAN[4].Kind := 11;
    br.CHAN[4].ObjId := 'e2e_thermo';
    br.CHAN[4].Name := 'E2E thermo';
    br.CHAN[4].MinV := 5.0; br.CHAN[4].MaxV := 35.0;
    br.CHAN[4].StepV := 0.5;
    br.CHAN[4].AutoWr := TRUE;
    br.CHAN[4].TempUnit := 'C';
    br.CHAN[4].Value := 19.5;
    br.CHAN[4].Value2 := 21.0;
    br.CHAN[4].Txt := 'off';
    END_IF;
    br();
    mask := 0;
    IF br.Connected THEN mask := mask + 1; END_IF;
END_PROGRAM
