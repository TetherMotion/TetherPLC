// t23_tcspline.st — fast spline inverse thermocouple conformance.
// F_AtcTcTempFast round-trips through the certified ITS-90 forward
// reference over the full range of every type, including the cryogenic
// region the NIST inverse polynomials do not cover. In LREAL the
// spline deviation is ~3e-4 degC; checks use 1e-3, the float32
// certification bound of the generated tables.
// flags0/flags1 AT %QB0/%QB1 — bit i set when check passes.
PROGRAM T23
VAR
    flags0 AT %QB0 : BYTE;
    flags1 AT %QB1 : BYTE;
    eM : LREAL;
    eK500 : LREAL;
    eK25 : LREAL;
END_VAR
    flags0 := 0; flags1 := 0;

    // ---- round-trips, one per type, full-range coverage ----
    IF ABS(F_AtcTcTempFast(TC_K, F_AtcTcEMF(TC_K, 100.0), 0.0) - 100.0)
        < 1.0e-3 THEN
        flags0 := flags0 + 1;
    END_IF;
    // cryogenic: NIST inverse K starts at -5.891 mV (~-200 degC);
    // -250 degC is spline-only coverage
    IF ABS(F_AtcTcTempFast(TC_K, F_AtcTcEMF(TC_K, -250.0), 0.0)
        - (-250.0)) < 1.0e-3 THEN
        flags0 := flags0 + 2;
    END_IF;
    IF ABS(F_AtcTcTempFast(TC_K, F_AtcTcEMF(TC_K, 1372.0), 0.0)
        - 1372.0) < 1.0e-3 THEN
        flags0 := flags0 + 4;
    END_IF;
    IF ABS(F_AtcTcTempFast(TC_E, F_AtcTcEMF(TC_E, -270.0), 0.0)
        - (-270.0)) < 1.0e-3 THEN
        flags0 := flags0 + 8;
    END_IF;
    IF ABS(F_AtcTcTempFast(TC_J, F_AtcTcEMF(TC_J, 1200.0), 0.0)
        - 1200.0) < 1.0e-3 THEN
        flags0 := flags0 + 16;
    END_IF;
    IF ABS(F_AtcTcTempFast(TC_N, F_AtcTcEMF(TC_N, -270.0), 0.0)
        - (-270.0)) < 1.0e-3 THEN
        flags0 := flags0 + 32;
    END_IF;
    IF ABS(F_AtcTcTempFast(TC_R, F_AtcTcEMF(TC_R, 1768.1), 0.0)
        - 1768.1) < 1.0e-3 THEN
        flags0 := flags0 + 64;
    END_IF;
    IF ABS(F_AtcTcTempFast(TC_S, F_AtcTcEMF(TC_S, -50.0), 0.0)
        - (-50.0)) < 1.0e-3 THEN
        flags0 := flags0 + 128;
    END_IF;

    IF ABS(F_AtcTcTempFast(TC_T, F_AtcTcEMF(TC_T, -270.0), 0.0)
        - (-270.0)) < 1.0e-3 THEN
        flags1 := flags1 + 1;
    END_IF;
    IF ABS(F_AtcTcTempFast(TC_B, F_AtcTcEMF(TC_B, 500.0), 0.0)
        - 500.0) < 1.0e-3 THEN
        flags1 := flags1 + 2;
    END_IF;
    IF ABS(F_AtcTcTempFast(TC_B, F_AtcTcEMF(TC_B, 1820.0), 0.0)
        - 1820.0) < 1.0e-3 THEN
        flags1 := flags1 + 4;
    END_IF;
    // type B gap coverage: 100 degC is below the NIST inverse start
    // (0.291 mV ~ 250 degC) but inside the unique-inverse region
    IF ABS(F_AtcTcTempFast(TC_B, F_AtcTcEMF(TC_B, 100.0), 0.0)
        - 100.0) < 1.0e-3 THEN
        flags1 := flags1 + 8;
    END_IF;

    // cold-junction compensation: measured emf = E(500) - E(25), CJ 25
    eK500 := F_AtcTcEMF(TC_K, 500.0);
    eK25 := F_AtcTcEMF(TC_K, 25.0);
    eM := eK500 - eK25;
    IF ABS(F_AtcTcTempFast(TC_K, eM, 25.0) - 500.0) < 1.0e-3 THEN
        flags1 := flags1 + 16;
    END_IF;

    // out-of-range -> sentinel, both ends
    IF F_AtcTcTempFast(TC_K, 55.0, 0.0) < -1.0E29 THEN
        flags1 := flags1 + 32;
    END_IF;
    IF F_AtcTcTempFast(TC_K, -7.0, 0.0) < -1.0E29 THEN
        flags1 := flags1 + 64;
    END_IF;
    // invalid cold junction propagates the sentinel
    IF F_AtcTcTempFast(TC_K, 1.0, 5000.0) < -1.0E29 THEN
        flags1 := flags1 + 128;
    END_IF;
END_PROGRAM
