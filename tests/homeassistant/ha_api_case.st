// ha_api_case.st — FB_HaApiEntity e2e against tests/homeassistant/ha_rest_fake.py.
// Exercises the three REST operations:
//   GET  /api/states/sensor.outdoor_temperature -> OutValue 21.5
//   POST /api/services/switch/turn_on           -> command accepted
//   POST /api/states/sensor.tplc_display        -> state write accepted
// mask %QD0 bits (expect 0x07):
//   b0 read value 21.5      b1 command HTTP 2xx      b2 write HTTP 2xx
PROGRAM ha_api_case
VAR
    rd : FB_HaApiEntity;
    cmd : FB_HaApiEntity;
    wr : FB_HaApiEntity;
    st : INT;
    wait : INT;
    mask AT %QD0 : UDINT;
END_VAR
    cmd.Command := FALSE;
    wr.Write := FALSE;
    IF st = 0 THEN
        mask := 0;
        rd.Execute := TRUE;
        rd.Cycle := T#100ms;
        rd.Timeout := T#2s;
        rd.Host := '127.0.0.1';
        rd.Port := 11891;
        rd.Token := 'eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJpc3MiOiJ0ZXN0LXBseSIsImlhdCI6MTcwMDAwMDAwMCwiZXhwIjoyMDAwMDAwMDAwfQ.sig_abcd1234-ABCD_xyz9876';
        rd.Entity := 'sensor.outdoor_temperature';
        rd.Kind := 0;

        cmd.Execute := TRUE;
        cmd.Cycle := T#10s;
        cmd.Timeout := T#2s;
        cmd.Host := '127.0.0.1';
        cmd.Port := 11891;
        cmd.Token := 'eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJpc3MiOiJ0ZXN0LXBseSIsImlhdCI6MTcwMDAwMDAwMCwiZXhwIjoyMDAwMDAwMDAwfQ.sig_abcd1234-ABCD_xyz9876';
        cmd.Entity := 'switch.circulation_pump';
        cmd.Kind := 2;
        cmd.BVal := TRUE;

        wr.Execute := TRUE;
        wr.Cycle := T#10s;
        wr.Timeout := T#2s;
        wr.Host := '127.0.0.1';
        wr.Port := 11891;
        wr.Token := 'eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJpc3MiOiJ0ZXN0LXBseSIsImlhdCI6MTcwMDAwMDAwMCwiZXhwIjoyMDAwMDAwMDAwfQ.sig_abcd1234-ABCD_xyz9876';
        wr.Entity := 'sensor.tplc_display';
        wr.Kind := 0;
        wr.Value := 42.0;
        wr.Unit := 'degC';
        wr.DevCls := 'temperature';
        wr.StatCls := 'measurement';
        wr.Prec := 1;
        st := 1;
    END_IF;

    // ---- 1. read ----
    IF st = 1 THEN
        IF rd.Connected AND rd.OutValue > 21.4 AND rd.OutValue < 21.6 THEN
            mask := mask + 1;
            st := 2;
        END_IF;
    END_IF;

    // ---- 2. command ----
    IF st = 2 THEN
        cmd.Command := TRUE;
        st := 3;
        wait := 0;
    END_IF;
    IF st = 3 THEN
        wait := wait + 1;
        IF cmd.Busy OR cmd.Done OR wait > 20 THEN
            st := 4;
        END_IF;
    END_IF;
    IF st = 4 THEN
        IF cmd.ReqCnt >= 2 OR wait > 200 THEN
            IF cmd.HttpCode >= 200 AND cmd.HttpCode < 300 THEN
                mask := mask + 2;
            END_IF;
            st := 5;
            wait := 0;
        ELSE
            wait := wait + 1;
        END_IF;
    END_IF;

    // ---- 3. write ----
    IF st = 5 THEN
        wr.Write := TRUE;
        st := 6;
        wait := 0;
    END_IF;
    IF st = 6 THEN
        wait := wait + 1;
        IF wr.Busy OR wr.Done OR wait > 20 THEN
            st := 7;
        END_IF;
    END_IF;
    IF st = 7 THEN
        IF wr.ReqCnt >= 2 OR wait > 200 THEN
            IF wr.HttpCode >= 200 AND wr.HttpCode < 300 THEN
                mask := mask + 4;
            END_IF;
            st := 8;
        ELSE
            wait := wait + 1;
        END_IF;
    END_IF;

    rd();
    cmd();
    wr();
END_PROGRAM
