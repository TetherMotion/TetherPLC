// ha_hmi_case.st — FB_HaBridge HMI kinds e2e over the python fake
// broker.  5 channels: select/light×2/cover/climate.  Broker --inject
// fires HA->PLC commands after each topic's subscription appears.
//
// The sim's virtual scan time is decoupled from wall-clock inject
// timing, so intermediate states can fall between scans — every check
// here latches END-state-persistent facts: the assertive command is
// the LAST one its channel receives (cover gets the position first,
// OPEN last, so both Value and Cmd=4 are observable).
//
// mask %QD0 bits (all must be 1 -> 0x0fff):
//   b0  Connected seen
//   b1  helper unit tests pass (F_HaJsonList/F_HaListIndex)
//   b2  select cmd 'manual' -> Cmd=3 (1-based option index)
//   b3  select AutoWr latched Txt='manual'
//   b4  lampa brightness cmd latched Value=65
//   b5  lampa positive brightness implies BVal (light on)
//   b6  lampb OFF coupling: Value 50 -> 0, BVal cleared (MsgCnt>0)
//   b7  cover cmd OPEN -> Cmd=4
//   b8  cover position cmd latched Value=42
//   b9  climate target temp cmd latched Value2=22.5
//   b10 climate mode cmd 'heat' -> Cmd=2 (default modes) + Txt latched
//   b11 TxCnt>=12 (avail + discovery + state publishes)
PROGRAM ha_hmi_case
VAR
    br : FB_HaBridge;
    st : INT;
    dcnt : UDINT;
    disarm : BOOL;
    mask AT %QD0 : UDINT;
    l2, l3, l4, l5, l6, l7, l8, l9, l10, l11 : BOOL;
END_VAR
    // ---- one-shot helper checks + bridge config ----
    IF st = 0 THEN
        mask := 0;
        IF F_HaJsonList('off,heat,auto') = '["off","heat","auto"]'
           AND F_HaJsonList('a, b ,c') = '["a","b","c"]'
           AND F_HaJsonList('') = '[]'
           AND F_HaListIndex('off,auto,manual', 'manual') = 3
           AND F_HaListIndex('off,auto,manual', 'off') = 1
           AND F_HaListIndex('off,auto,manual', 'x') = 0
           AND F_HaListIndex('a, b ,c', 'b') = 2 THEN
            mask := mask + 2;                    // b1 all-or-nothing
        END_IF;
        // ---- bridge config ----
        br.Execute := TRUE;
        br.CycleTime := 0.01;
        br.Dev := 'hmi1';
        br.Host := '127.0.0.1';
        br.Port := 11884;
        br.ClientId := 'ha-hmi-e2e';
        br.ConnectMs := 3000;
        br.KeepAlive := 60;
        br.Clean := TRUE;
        br.BackoffMin := 500;
        br.BackoffMax := 2000;
        br.HbS := 0;
        // ch1 select (both, AutoWr)
        br.CHAN[1].En := TRUE;  br.CHAN[1].Kind := 8;
        br.CHAN[1].ObjId := 'mode_sel';
        br.CHAN[1].Name := 'Mode "sel" \ unit'; // exercises JSON escaping
        br.CHAN[1].Opts := 'off,auto,manual';
        br.CHAN[1].AutoWr := TRUE;
        br.CHAN[1].Txt := 'off';
        // ch2 light A (both, AutoWr) — receives only a brightness cmd
        br.CHAN[2].En := TRUE;  br.CHAN[2].Kind := 9;
        br.CHAN[2].ObjId := 'lampa';
        br.CHAN[2].Name := 'Lamp A';
        br.CHAN[2].AutoWr := TRUE;
        br.CHAN[2].Value := 0.0;
        br.CHAN[2].BVal := FALSE;
        // ch3 light B (both, AutoWr) — starts on at 50, receives OFF
        br.CHAN[3].En := TRUE;  br.CHAN[3].Kind := 9;
        br.CHAN[3].ObjId := 'lampb';
        br.CHAN[3].Name := 'Lamp B';
        br.CHAN[3].AutoWr := TRUE;
        br.CHAN[3].Value := 50.0;
        br.CHAN[3].BVal := TRUE;
        // ch4 cover (both, AutoWr) — position first, OPEN last
        br.CHAN[4].En := TRUE;  br.CHAN[4].Kind := 10;
        br.CHAN[4].ObjId := 'shutter';
        br.CHAN[4].Name := 'Shutter';
        br.CHAN[4].AutoWr := TRUE;
        br.CHAN[4].Value := 0.0;
        // ch5 climate (both, AutoWr, default modes, 5..35 step 0.5)
        br.CHAN[5].En := TRUE;  br.CHAN[5].Kind := 11;
        br.CHAN[5].ObjId := 'thermo';
        br.CHAN[5].Name := 'Thermostat';
        br.CHAN[5].MinV := 5.0; br.CHAN[5].MaxV := 35.0;
        br.CHAN[5].StepV := 0.5;
        br.CHAN[5].AutoWr := TRUE;
        br.CHAN[5].TempUnit := 'C';
        br.CHAN[5].Value := 19.5;
        br.CHAN[5].Value2 := 21.0;
        br.CHAN[5].Txt := 'off';
        st := 1;
    END_IF;

    br();

    // disable the cover channel once its checks have latched — the
    // bridge must retract its retained discovery config with an empty
    // publish (broker log assertion in ha_hmi_io.sh)
    IF l7 AND l8 AND NOT disarm THEN
        disarm := TRUE;
        br.CHAN[4].En := FALSE;
    END_IF;

    IF st = 1 THEN
        IF br.Connected THEN
            mask := mask + 1;                 // b0
            st := 2;
        END_IF;
        IF st < 90 AND br.Err THEN st := 90; END_IF;
    END_IF;

    IF st = 2 THEN
        // wait for discovery + subscriptions + first publishes
        IF br.TxCnt >= 12 THEN
            st := 3;
        END_IF;
        IF st < 90 AND br.Err THEN st := 90; END_IF;
    END_IF;

    IF st >= 3 AND st < 90 THEN
        // every check is end-state-persistent: once true it stays
        // true, so scan-vs-wallclock timing cannot skip it
        IF br.CHAN[1].Cmd = 3 AND NOT l2 THEN
            mask := mask + 4; l2 := TRUE;                    // b2
        END_IF;
        IF br.CHAN[1].Txt = 'manual' AND br.CHAN[1].MsgCnt > 0
           AND NOT l3 THEN
            mask := mask + 8; l3 := TRUE;                    // b3
        END_IF;
        IF br.CHAN[2].Value > 64.5 AND br.CHAN[2].Value < 65.5
           AND br.CHAN[2].MsgCnt > 0 AND NOT l4 THEN
            mask := mask + 16; l4 := TRUE;                   // b4
        END_IF;
        IF br.CHAN[2].BVal AND br.CHAN[2].MsgCnt > 0 AND NOT l5 THEN
            mask := mask + 32; l5 := TRUE;                   // b5
        END_IF;
        IF br.CHAN[3].MsgCnt > 0 AND NOT br.CHAN[3].BVal
           AND br.CHAN[3].Value = 0.0 AND br.CHAN[3].Cmd = 2
           AND NOT l6 THEN
            mask := mask + 64; l6 := TRUE;                   // b6
        END_IF;
        IF br.CHAN[4].Cmd = 4 AND NOT l7 THEN
            mask := mask + 128; l7 := TRUE;                  // b7
        END_IF;
        IF br.CHAN[4].Value > 41.5 AND br.CHAN[4].Value < 42.5
           AND br.CHAN[4].MsgCnt > 0 AND NOT l8 THEN
            mask := mask + 256; l8 := TRUE;                  // b8
        END_IF;
        IF br.CHAN[5].Value2 > 22.4 AND br.CHAN[5].Value2 < 22.6
           AND br.CHAN[5].MsgCnt > 0 AND NOT l9 THEN
            mask := mask + 512; l9 := TRUE;                  // b9
        END_IF;
        IF br.CHAN[5].Cmd = 2 AND br.CHAN[5].Txt = 'heat'
           AND br.CHAN[5].MsgCnt > 0 AND NOT l10 THEN
            mask := mask + 1024; l10 := TRUE;                // b10
        END_IF;
        IF br.TxCnt >= 12 AND NOT l11 THEN
            mask := mask + 2048; l11 := TRUE;                // b11
        END_IF;
    END_IF;

    IF st >= 90 THEN
        mask := 16#DEAD;
    END_IF;
END_PROGRAM
