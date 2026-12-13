// t22_sensors.st — sensor linearization conformance: ITS-90
// thermocouples (fwd/inv + cold junction + range), RTDs (PT CVD +
// sub-zero correction, Ni DIN 43760), NTC beta/Steinhart-Hart, and
// the FB_AtcTcIn/FB_AtcRtdIn/FB_AtcNtcIn pin wrappers.
// Reference values are NIST ITS-90 / IEC 60751 / DIN 43760.
// flags0..3 AT %QB0..%QB3 — bit i of flagsN set when check N*8+i passes.
PROGRAM T22
VAR
    flags0 AT %QB0 : BYTE;
    flags1 AT %QB1 : BYTE;
    flags2 AT %QB2 : BYTE;
    flags3 AT %QB3 : BYTE;
    tcIn : FB_AtcTcIn;
    tcInBad : FB_AtcTcIn;
    rtdIn : FB_AtcRtdIn;
    rtdInBad : FB_AtcRtdIn;
    ntcInB : FB_AtcNtcIn;
    ntcInS : FB_AtcNtcIn;
    eK100 : LREAL;
    eK500 : LREAL;
    eK25 : LREAL;
    eM : LREAL;
    rPt100 : LREAL;
    rPt500m200 : LREAL;
    rNi100m60 : LREAL;
END_VAR
    flags0 := 0; flags1 := 0; flags2 := 0; flags3 := 0;
    // ---- thermocouple forward (mV) ----
    eK100 := F_AtcTcEMF(TC_K, 100.0);            // 4.096230
    IF ABS(eK100 - 4.096230) < 5.0e-4 THEN flags0 := flags0 + 1; END_IF;
    IF ABS(F_AtcTcEMF(TC_T, -200.0) - (-5.602961)) < 5.0e-4 THEN
        flags0 := flags0 + 2;
    END_IF;
    IF ABS(F_AtcTcEMF(TC_J, 750.0) - 42.280518) < 5.0e-4 THEN
        flags0 := flags0 + 4;
    END_IF;
    IF ABS(F_AtcTcEMF(TC_B, 1000.0) - 4.834339) < 5.0e-4 THEN
        flags0 := flags0 + 8;
    END_IF;
    IF ABS(F_AtcTcEMF(TC_E, 500.0) - 37.005354) < 5.0e-4 THEN
        flags0 := flags0 + 16;
    END_IF;
    IF ABS(F_AtcTcEMF(TC_S, -50.0) - (-0.235555)) < 5.0e-4 THEN
        flags0 := flags0 + 32;
    END_IF;

    // ---- thermocouple inverse (degC) ----
    IF ABS(F_AtcTcTemp(TC_K, 4.096230, 0.0) - 100.0) < 0.06 THEN
        flags0 := flags0 + 64;
    END_IF;
    IF ABS(F_AtcTcTemp(TC_J, 42.280518, 0.0) - 750.0) < 0.06 THEN
        flags0 := flags0 + 128;
    END_IF;

    // cold-junction compensation: measured emf = E(500)-E(25), CJ=25
    eK500 := F_AtcTcEMF(TC_K, 500.0);
    eK25 := F_AtcTcEMF(TC_K, 25.0);
    eM := eK500 - eK25;
    IF ABS(F_AtcTcTemp(TC_K, eM, 25.0) - 500.0) < 0.06 THEN
        flags1 := flags1 + 1;
    END_IF;
    // out-of-range emf -> sentinel
    IF F_AtcTcTemp(TC_K, 55.0, 0.0) < -1.0E29 THEN
        flags1 := flags1 + 2;
    END_IF;

    // ---- RTD forward (ohm) ----
    rPt100 := F_AtcRtdR(RTD_PT100, 100.0);         // 138.5055
    IF ABS(rPt100 - 138.5055) < 1.0e-3 THEN flags1 := flags1 + 4; END_IF;
    IF ABS(F_AtcRtdR(RTD_PT1000, -200.0) - 185.2008) < 1.0e-3 THEN
        flags1 := flags1 + 8;
    END_IF;
    IF ABS(F_AtcRtdR(RTD_NI1000, 100.0) - 1617.785) < 1.0e-2 THEN
        flags1 := flags1 + 16;
    END_IF;
    IF ABS(F_AtcRtdR(RTD_PT500, 850.0) - 1952.4056) < 1.0e-3 THEN
        flags1 := flags1 + 32;
    END_IF;

    // ---- RTD inverse (degC) ----
    IF ABS(F_AtcRtdT(RTD_PT100, rPt100) - 100.0) < 0.01 THEN
        flags1 := flags1 + 64;
    END_IF;
    // PT500 deep sub-zero exercises the UliEngineering correction
    rPt500m200 := F_AtcRtdR(RTD_PT500, -200.0);    // 92.6004
    IF ABS(F_AtcRtdT(RTD_PT500, rPt500m200) - (-200.0)) < 0.01 THEN
        flags1 := flags1 + 128;
    END_IF;

    // Ni100 Newton inverse round-trip at -60 degC
    rNi100m60 := F_AtcRtdR(RTD_NI100, -60.0);      // 69.5203
    IF ABS(F_AtcRtdT(RTD_NI100, rNi100m60) - (-60.0)) < 0.01 THEN
        flags2 := flags2 + 1;
    END_IF;
    IF F_AtcRtdT(RTD_PT100, 500.0) < -1.0E29 THEN  // > R(850)
        flags2 := flags2 + 2;
    END_IF;
    IF F_AtcRtdR(RTD_PT100, 900.0) < -1.0E29 THEN
        flags2 := flags2 + 4;
    END_IF;

    // ---- NTC ----
    IF ABS(F_AtcNtcBetaT(10000.0, 10000.0, 3950.0) - 25.0) < 1.0e-6 THEN
        flags2 := flags2 + 8;
    END_IF;
    // R(85C) = 1086.6708 for R25=10k Beta=3950
    IF ABS(F_AtcNtcBetaT(1086.6707693930255, 10000.0, 3950.0) - 85.0)
        < 0.01 THEN
        flags2 := flags2 + 16;
    END_IF;
    IF ABS(F_AtcNtcSHT(6800.0, 1.0e-3, 2.5e-4, 1.0e-7) - 32.20362) < 0.01
    THEN
        flags2 := flags2 + 32;
    END_IF;
    IF F_AtcNtcBetaT(-1.0, 10000.0, 3950.0) < -1.0E29 THEN
        flags2 := flags2 + 64;
    END_IF;

    // ---- FB wrappers (single scan, FiltT off) ----
    tcIn(Execute := TRUE, Kind := TC_K, Emf := 4.096230, ColdJ := 0.0,
         FiltT := 0.0, CycleTime := 0.1, Reset := FALSE);
    IF tcIn.Done AND tcIn.Valid
        AND ABS(tcIn.TempC - 100.0) < 0.06 THEN
        flags2 := flags2 + 128;
    END_IF;
    tcInBad(Execute := TRUE, Kind := TC_K, Emf := 55.0, ColdJ := 0.0,
            FiltT := 0.0, CycleTime := 0.1, Reset := FALSE);
    IF tcInBad.Done AND NOT tcInBad.Valid THEN
        flags3 := flags3 + 1;
    END_IF;
    // RTD FB with 2-wire lead compensation: R_meas = R_true + 2*LeadR
    rtdIn(Execute := TRUE, Kind := RTD_PT100,
          Resistance := 138.5055 + 3.0, LeadR := 1.5,
          FiltT := 0.0, CycleTime := 0.1, Reset := FALSE);
    IF rtdIn.Done AND rtdIn.Valid
        AND ABS(rtdIn.TempC - 100.0) < 0.01 THEN
        flags3 := flags3 + 2;
    END_IF;
    rtdInBad(Execute := TRUE, Kind := RTD_PT100, Resistance := 0.0,
             LeadR := 0.0, FiltT := 0.0, CycleTime := 0.1, Reset := FALSE);
    IF rtdInBad.Done AND NOT rtdInBad.Valid THEN
        flags3 := flags3 + 4;
    END_IF;
    // NTC FB, beta model: R25=10k Beta=3950, R=10k -> 25 degC
    ntcInB(Execute := TRUE, Model := NTC_BETA, Resistance := 10000.0,
           Par1 := 10000.0, Par2 := 3950.0, Par3 := 0.0,
           FiltT := 0.0, CycleTime := 0.1, Reset := FALSE);
    IF ntcInB.Done AND ntcInB.Valid
        AND ABS(ntcInB.TempC - 25.0) < 1.0e-6 THEN
        flags3 := flags3 + 8;
    END_IF;
    // NTC FB, Steinhart-Hart: R=6800 -> 32.20362 degC
    ntcInS(Execute := TRUE, Model := NTC_SH, Resistance := 6800.0,
           Par1 := 1.0e-3, Par2 := 2.5e-4, Par3 := 1.0e-7,
           FiltT := 0.0, CycleTime := 0.1, Reset := FALSE);
    IF ntcInS.Done AND ntcInS.Valid
        AND ABS(ntcInS.TempC - 32.20362) < 0.01 THEN
        flags3 := flags3 + 16;
    END_IF;

END_PROGRAM
