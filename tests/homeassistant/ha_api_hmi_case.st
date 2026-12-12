// ha_api_hmi_case.st — FB_HaApiEntity REST e2e for control kinds 8-11
// against tests/homeassistant/ha_rest_fake.py.  Exercises the service
// calls the MQTT path cannot reach:
//   kind 8 select   -> POST /api/services/select/select        {"option":...}
//   kind 9 light    -> POST /api/services/light/turn_on|off    {"brightness_pct":...}
//   kind 10 cover   -> POST /api/services/cover/set_cover_position {"position":...}
//   kind 11 climate -> POST /api/services/climate/set_temperature {"temperature":...}
//                     + GET state read -> OutValue2 from attributes.temperature
// mask %QD0 bits (expect 0x3F):
//   b0 climate OutValue2 ~21.0   b1 select cmd 2xx   b2 light on 2xx
//   b3 light off 2xx            b4 cover write 2xx  b5 climate cmd 2xx
PROGRAM ha_api_hmi_case
VAR
    sel : FB_HaApiEntity;
    lit : FB_HaApiEntity;
    cov : FB_HaApiEntity;
    clm : FB_HaApiEntity;
    st : INT;
    wait : INT;
    mask AT %QD0 : UDINT;
END_VAR
    sel.Command := FALSE;
    lit.Command := FALSE;
    cov.Write := FALSE;
    clm.Command := FALSE;
    clm.Read := FALSE;
    IF st = 0 THEN
        mask := 0;

        sel.Execute := TRUE;
        sel.Cycle := T#10s;
        sel.Timeout := T#2s;
        sel.Host := '127.0.0.1';
        sel.Port := 11892;
        sel.Token := 'test';
        sel.Entity := 'select.hvac_mode';
        sel.Kind := 8;
        sel.Txt := 'auto';

        lit.Execute := TRUE;
        lit.Cycle := T#10s;
        lit.Timeout := T#2s;
        lit.Host := '127.0.0.1';
        lit.Port := 11892;
        lit.Token := 'test';
        lit.Entity := 'light.kitchen';
        lit.Kind := 9;
        lit.Value := 60.0;
        lit.BVal := TRUE;

        cov.Execute := TRUE;
        cov.Cycle := T#10s;
        cov.Timeout := T#2s;
        cov.Host := '127.0.0.1';
        cov.Port := 11892;
        cov.Token := 'test';
        cov.Entity := 'cover.garage';
        cov.Kind := 10;
        cov.Value := 45.0;

        clm.Execute := TRUE;
        clm.Cycle := T#10s;
        clm.Timeout := T#2s;
        clm.Host := '127.0.0.1';
        clm.Port := 11892;
        clm.Token := 'test';
        clm.Entity := 'climate.thermostat';
        clm.Kind := 11;
        clm.Value2 := 21.5;
        clm.Read := TRUE;
        st := 1;
    END_IF;

    // ---- 1. climate readback: poll GET until OutValue2 lands ----
    IF st = 1 THEN
        IF clm.Connected AND clm.OutValue2 > 20.9 AND clm.OutValue2 < 21.1 THEN
            mask := mask + 1;
            st := 2;
        END_IF;
    END_IF;

    // ---- 2. select command ----
    IF st = 2 THEN
        sel.Command := TRUE;
        st := 3;
        wait := 0;
    END_IF;
    IF st = 3 THEN
        wait := wait + 1;
        IF sel.Busy OR sel.Done OR wait > 20 THEN st := 4; END_IF;
    END_IF;
    IF st = 4 THEN
        IF sel.ReqCnt >= 2 OR wait > 200 THEN
            IF sel.HttpCode >= 200 AND sel.HttpCode < 300 THEN
                mask := mask + 2;
            END_IF;
            st := 5;
            wait := 0;
        ELSE
            wait := wait + 1;
        END_IF;
    END_IF;

    // ---- 3. light on (brightness_pct) ----
    IF st = 5 THEN
        lit.Command := TRUE;
        st := 6;
        wait := 0;
    END_IF;
    IF st = 6 THEN
        wait := wait + 1;
        IF lit.Busy OR lit.Done OR wait > 20 THEN st := 7; END_IF;
    END_IF;
    IF st = 7 THEN
        IF lit.ReqCnt >= 2 OR wait > 200 THEN
            IF lit.HttpCode >= 200 AND lit.HttpCode < 300 THEN
                mask := mask + 4;
            END_IF;
            st := 8;
            wait := 0;
        ELSE
            wait := wait + 1;
        END_IF;
    END_IF;

    // ---- 4. light off ----
    IF st = 8 THEN
        lit.BVal := FALSE;
        lit.Command := TRUE;
        st := 9;
        wait := 0;
    END_IF;
    IF st = 9 THEN
        wait := wait + 1;
        IF lit.Busy OR lit.Done OR wait > 20 THEN st := 10; END_IF;
    END_IF;
    IF st = 10 THEN
        IF lit.ReqCnt >= 3 OR wait > 200 THEN
            IF lit.HttpCode >= 200 AND lit.HttpCode < 300 THEN
                mask := mask + 8;
            END_IF;
            st := 11;
            wait := 0;
        ELSE
            wait := wait + 1;
        END_IF;
    END_IF;

    // ---- 5. cover position via Write pulse (kinds >= 8 route Write -> service) ----
    IF st = 11 THEN
        cov.Write := TRUE;
        st := 12;
        wait := 0;
    END_IF;
    IF st = 12 THEN
        wait := wait + 1;
        IF cov.Busy OR cov.Done OR wait > 20 THEN st := 13; END_IF;
    END_IF;
    IF st = 13 THEN
        IF cov.ReqCnt >= 2 OR wait > 200 THEN
            IF cov.HttpCode >= 200 AND cov.HttpCode < 300 THEN
                mask := mask + 16;
            END_IF;
            st := 14;
            wait := 0;
        ELSE
            wait := wait + 1;
        END_IF;
    END_IF;

    // ---- 6. climate set_temperature ----
    IF st = 14 THEN
        clm.Command := TRUE;
        st := 15;
        wait := 0;
    END_IF;
    IF st = 15 THEN
        wait := wait + 1;
        IF clm.Busy OR clm.Done OR wait > 20 THEN st := 16; END_IF;
    END_IF;
    IF st = 16 THEN
        IF clm.ReqCnt >= 2 OR wait > 200 THEN
            IF clm.HttpCode >= 200 AND clm.HttpCode < 300 THEN
                mask := mask + 32;
            END_IF;
            st := 17;
        ELSE
            wait := wait + 1;
        END_IF;
    END_IF;

    sel();
    lit();
    cov();
    clm();
END_PROGRAM
