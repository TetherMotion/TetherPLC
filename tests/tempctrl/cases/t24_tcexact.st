// t24_tcexact.st — safeguarded-Newton inverse thermocouple conformance.
// F_AtcTcTempExact inverts the ITS-90 forward reference in LREAL:
// spline-seeded safeguarded Newton, ~1e-10 degC typical accuracy.
// Checks use 1e-6 degC — far inside the 1e-3 spline bound — while
// still leaving margin for the fixed-iteration F_AtcExp used by the
// K exponential term. flags0/flags1 AT %QB0/%QB1 — bit i set on pass.
PROGRAM T24
VAR
    flags0 AT %QB0 : BYTE;
    flags1 AT %QB1 : BYTE;
    eM : LREAL;
    eK500 : LREAL;
    eK25 : LREAL;
END_VAR
    flags0 := 0; flags1 := 0;

    // ---- round-trips, one per type, full-range coverage ----
    IF ABS(F_AtcTcTempExact(TC_K, F_AtcTcEMF(TC_K, 100.0), 0.0) - 100.0)
        < 1.0e-6 THEN
        flags0 := flags0 + 1;
    END_IF;
    // cryogenic: below the NIST inverse start, Newton covers it
    IF ABS(F_AtcTcTempExact(TC_K, F_AtcTcEMF(TC_K, -250.0), 0.0)
        - (-250.0)) < 1.0e-6 THEN
        flags0 := flags0 + 2;
    END_IF;
    IF ABS(F_AtcTcTempExact(TC_K, F_AtcTcEMF(TC_K, 1372.0), 0.0)
        - 1372.0) < 1.0e-6 THEN
        flags0 := flags0 + 4;
    END_IF;
    IF ABS(F_AtcTcTempExact(TC_E, F_AtcTcEMF(TC_E, -270.0), 0.0)
        - (-270.0)) < 1.0e-6 THEN
        flags0 := flags0 + 8;
    END_IF;
    IF ABS(F_AtcTcTempExact(TC_J, F_AtcTcEMF(TC_J, 1200.0), 0.0)
        - 1200.0) < 1.0e-6 THEN
        flags0 := flags0 + 16;
    END_IF;
    IF ABS(F_AtcTcTempExact(TC_N, F_AtcTcEMF(TC_N, -270.0), 0.0)
        - (-270.0)) < 1.0e-6 THEN
        flags0 := flags0 + 32;
    END_IF;
    IF ABS(F_AtcTcTempExact(TC_R, F_AtcTcEMF(TC_R, 1768.1), 0.0)
        - 1768.1) < 1.0e-6 THEN
        flags0 := flags0 + 64;
    END_IF;
    IF ABS(F_AtcTcTempExact(TC_S, F_AtcTcEMF(TC_S, -50.0), 0.0)
        - (-50.0)) < 1.0e-6 THEN
        flags0 := flags0 + 128;
    END_IF;

    IF ABS(F_AtcTcTempExact(TC_T, F_AtcTcEMF(TC_T, -270.0), 0.0)
        - (-270.0)) < 1.0e-6 THEN
        flags1 := flags1 + 1;
    END_IF;
    IF ABS(F_AtcTcTempExact(TC_B, F_AtcTcEMF(TC_B, 500.0), 0.0)
        - 500.0) < 1.0e-6 THEN
        flags1 := flags1 + 2;
    END_IF;
    IF ABS(F_AtcTcTempExact(TC_B, F_AtcTcEMF(TC_B, 1820.0), 0.0)
        - 1820.0) < 1.0e-6 THEN
        flags1 := flags1 + 4;
    END_IF;
    // type B: 100 degC sits in the low-emf region below the NIST
    // inverse start; emf is small but positive -> unique branch
    IF ABS(F_AtcTcTempExact(TC_B, F_AtcTcEMF(TC_B, 100.0), 0.0)
        - 100.0) < 1.0e-6 THEN
        flags1 := flags1 + 8;
    END_IF;

    // cold-junction compensation: measured emf = E(500) - E(25), CJ 25
    eK500 := F_AtcTcEMF(TC_K, 500.0);
    eK25 := F_AtcTcEMF(TC_K, 25.0);
    eM := eK500 - eK25;
    IF ABS(F_AtcTcTempExact(TC_K, eM, 25.0) - 500.0) < 1.0e-6 THEN
        flags1 := flags1 + 16;
    END_IF;

    // type B emf <= 0 is the non-monotone dip: ambiguous, sentinel
    IF F_AtcTcTempExact(TC_B, -0.001, 0.0) < -1.0E29 THEN
        flags1 := flags1 + 32;
    END_IF;
    // out-of-range -> sentinel, both ends
    IF F_AtcTcTempExact(TC_K, 55.0, 0.0) < -1.0E29 THEN
        flags1 := flags1 + 64;
    END_IF;
    IF F_AtcTcTempExact(TC_K, -7.0, 0.0) < -1.0E29 THEN
        flags1 := flags1 + 128;
    END_IF;
END_PROGRAM
