// ha_import_case.st — FB_HaBridge kind 7 (existing HA entity mirror)
// over the python fake broker.  Subscribes to two HA statestream
// topics and parses a numeric + a bool state.
// mask %QD0 bits (all must be 1 -> 0x0f):
//   b0 Connected seen          b2 bool state ON -> OutBVal
//   b1 numeric 23.5 -> Value   b3 both channels received a message
PROGRAM ha_import_case
VAR
    br : FB_HaBridge;
    st : INT;
    mask AT %QD0 : UDINT;
    n, b : BOOL;
END_VAR
    IF st = 0 THEN
        mask := 0;
        br.Execute := TRUE;
        br.CycleTime := 0.01;
        br.Dev := 'plc1';
        br.Host := '127.0.0.1';
        br.Port := 11884;
        br.ClientId := 'ha-import-e2e';
        br.ConnectMs := 3000;
        br.KeepAlive := 60;
        br.Clean := TRUE;
        br.BackoffMin := 500;
        br.BackoffMax := 2000;
        br.HbS := 0;
        // ch1: numeric HA sensor mirror
        br.CHAN[1].En := TRUE;
        br.CHAN[1].Kind := 7;
        br.CHAN[1].ObjId := 'outdoor_temp';
        br.CHAN[1].Name := 'Outdoor temp';
        br.CHAN[1].Topic := 'homeassistant/sensor/outdoor_temp/state';
        // ch2: bool HA binary_sensor mirror
        br.CHAN[2].En := TRUE;
        br.CHAN[2].Kind := 7;
        br.CHAN[2].ObjId := 'door';
        br.CHAN[2].Name := 'Door';
        br.CHAN[2].Topic := 'homeassistant/binary_sensor/door/state';
        st := 1;
    END_IF;

    br();

    IF st = 1 THEN
        IF br.Connected THEN
            mask := mask + 1;
            st := 2;
        END_IF;
    END_IF;

    IF st = 2 THEN
        IF br.CHAN[1].MsgCnt > 0 AND NOT n THEN
            IF br.CHAN[1].Value > 23.4 AND br.CHAN[1].Value < 23.6 THEN
                mask := mask + 2;
            END_IF;
            n := TRUE;
        END_IF;
        IF br.CHAN[2].MsgCnt > 0 AND NOT b THEN
            IF br.CHAN[2].BVal THEN
                mask := mask + 4;
            END_IF;
            b := TRUE;
        END_IF;
        IF n AND b THEN
            mask := mask + 8;
            st := 3;
        END_IF;
    END_IF;
END_PROGRAM
