// ha_wss_case.st — FB_HaApi OP5 over TLS (wss) against the TLS fake.
// Same mask contract as ha_ws_case.st.
PROGRAM ha_wss_case
VAR
    api : FB_HaApi;
    st : INT;
    evCnt : INT;
    s0 : BOOL;
    s1 : BOOL;
    s2 : BOOL;
    mask AT %QD0 : UDINT;
END_VAR
    IF st = 0 THEN
        api.OP := 5;
        api.EXEC := TRUE;
        api.HOST := 'wss://127.0.0.1:11993';
        api.TOKEN := 'test';
        api.ENTITY := 'sensor.outdoor_temperature';
        api.TIMEOUT := T#3s;
        st := 1;
    END_IF;
    api();
    IF api.HTTPCODE = 101 THEN s0 := TRUE; END_IF;
    IF api.EVENT THEN
        evCnt := evCnt + 1;
        IF api.RXENTITY = 'sensor.outdoor_temperature' THEN
            s1 := TRUE;
        END_IF;
    END_IF;
    IF s1 AND evCnt > 0 AND api.OUTVALUE > 20.9 AND api.OUTVALUE < 23.6 THEN
        s2 := TRUE;
    END_IF;
    mask := 0;
    IF s0 THEN mask := mask + 1; END_IF;
    IF s1 THEN mask := mask + 2; END_IF;
    IF s2 THEN mask := mask + 4; END_IF;
END_PROGRAM
