// atc_tempctrl.st — Atc_TempCtrl: advanced temperature control library.
// Pure-ST, no services or hardware: every block takes CycleTime (s) and
// is deterministic per scan. Package as a `kind="library"` .tplc and
// consume into a program with `tplcc build prog.st --lib atc.tplc`.
//
//   tplcc build --library --name Atc_TempCtrl \
//       libraries/tempctrl/atc_tempctrl.st -o atc_tempctrl.tplc
//
// Layers:
//   math      F_AtcExp F_AtcLn F_AtcSqrt F_AtcPow   (fixed-iteration
//             LREAL — no libm in generated code)
//   signal    FB_AtcPt1 FB_AtcRateLim FB_AtcPwm FB_AtcHeatCool
//   classic   FB_AtcPid FB_AtcCascadePid FB_AtcSmith
//   state     FB_AtcLqr FB_AtcLqg FB_AtcModel2s
//   solvers   FB_AtcDare3 (3x3 DARE, Kleinman + Lyapunov squaring)
//             FB_AtcLqrTune (servo LQR) FB_AtcKalmanTune (Kalman L)
//   autotune  FB_AtcRelayTune (Astrom relay -> Ku/Tu -> PID rules)
//             FB_AtcStepIdent (open-loop step -> FOPDT K/Tau/Theta)
//             FB_AtcTuneRules (IMC/SIMC/ZN/CC/AMIGO from FOPDT)
//   profile   ST_AtcSeg + FB_AtcProfile (ramp/dwell/step/loop/end,
//             guaranteed soak, PV-start, per-segment event word)
//   sensors   F_AtcTcEMF/F_AtcTcTemp (ITS-90 TC B,E,J,K,N,R,S,T,
//             cold-junction comp), F_AtcTcTempFast (spline inverse,
//             3e-4 degC, full-range coverage), F_AtcTcTempExact
//             (safeguarded-Newton inverse, ~1e-10 degC, float64),
//             F_AtcRtdR/F_AtcRtdT (PT100/500/1000
//             CVD + sub-zero correction, Ni100/Ni1000 DIN 43760),
//             F_AtcNtcBetaT/F_AtcNtcSHT, and pin-driven FB_AtcTcIn /
//             FB_AtcRtdIn / FB_AtcNtcIn wrappers with PT1 filtering
//
// Conventions: all temperatures and outputs are LREAL; Out in % unless
// noted. FB inputs not bound in a call keep their last value (normal
// IEC semantics) — inputs with documented defaults are initialized so.
// FB_AtcProfile segment arrays cannot be call-bound (aggregate); write
// SEG[i].FIELD member-wise before invoking the block.
// Anti-windup: PID-family blocks back-calculate the integrator on
// saturation so the output leaves the limit as soon as the error
// reverses; HoldI freezes integration (cascade inner-limit coupling).

// ============================ math ============================

// F_AtcExp — e^x, range-reduced by ln2 + 10th-order Taylor on
// [-ln2/2, ln2/2] then exact 2^k scaling. |x| clamped to +/-700.
FUNCTION F_AtcExp : LREAL
VAR_INPUT
    X : LREAL; // exponent — e^x is computed, clamped to +/-700
END_VAR
VAR
    k : DINT;
    i : DINT;
    r : LREAL;
    t : LREAL;
    s : LREAL;
    xc : LREAL;
END_VAR
    xc := X;
    IF xc > 700.0 THEN xc := 700.0; END_IF;
    IF xc < -700.0 THEN xc := -700.0; END_IF;
    k := ROUND(xc / 0.6931471805599453);
    r := xc - DINT_TO_LREAL(k) * 0.6931471805599453;
    // Taylor sum_{n=0}^{10} r^n/n! — Horner form
    t := 1.0;
    s := 1.0;
    FOR i := 1 TO 10 DO
        t := t * r / DINT_TO_LREAL(i);
        s := s + t;
    END_FOR;
    // scale by 2^k (|k| <= 1011 for |x|<=700)
    IF k > 0 THEN
        FOR i := 1 TO k DO s := s * 2.0; END_FOR;
    ELSIF k < 0 THEN
        FOR i := 1 TO -k DO s := s * 0.5; END_FOR;
    END_IF;
    F_AtcExp := s;
END_FUNCTION

// F_AtcLn — ln(x), x>0. Reduces x = m*2^k with m in [1,2), then the
// atanh series ln m = 2*(t + t^3/3 + t^5/5 + ...), t=(m-1)/(m+1),
// 12 terms. x<=0 returns -1.0e300 (callers must guard).
FUNCTION F_AtcLn : LREAL
VAR_INPUT
    X : LREAL; // argument — must be > 0; x <= 0 returns -1e300
END_VAR
VAR
    m : LREAL;
    t : LREAL;
    t2 : LREAL;
    tp : LREAL;
    s : LREAL;
    k : DINT;
    i : DINT;
END_VAR
    IF X <= 0.0 THEN
        F_AtcLn := -1.0e300;
        RETURN;
    END_IF;
    m := X;
    k := 0;
    WHILE m >= 2.0 DO
        m := m * 0.5;
        k := k + 1;
    END_WHILE;
    WHILE m < 1.0 DO
        m := m * 2.0;
        k := k - 1;
    END_WHILE;
    t := (m - 1.0) / (m + 1.0);
    t2 := t * t;
    tp := t;
    s := 0.0;
    FOR i := 0 TO 11 DO
        s := s + tp / DINT_TO_LREAL(2 * i + 1);
        tp := tp * t2;
    END_FOR;
    F_AtcLn := 2.0 * s + DINT_TO_LREAL(k) * 0.6931471805599453;
END_FUNCTION

// F_AtcSqrt — Newton on the normalized range [0.25,4) (9 iterations),
// exact 4^k scaling. x<=0 returns 0.
FUNCTION F_AtcSqrt : LREAL
VAR_INPUT
    X : LREAL; // argument — x <= 0 returns 0
END_VAR
VAR
    m : LREAL;
    s : LREAL;
    k : DINT;
    i : DINT;
END_VAR
    IF X <= 0.0 THEN
        F_AtcSqrt := 0.0;
        RETURN;
    END_IF;
    m := X;
    k := 0;
    WHILE m >= 4.0 DO
        m := m * 0.25;
        k := k + 1;
    END_WHILE;
    WHILE m < 0.25 DO
        m := m * 4.0;
        k := k - 1;
    END_WHILE;
    s := 0.5 * (1.0 + m);
    i := 9;
    WHILE i > 0 DO
        s := 0.5 * (s + m / s);
        i := i - 1;
    END_WHILE;
    WHILE k > 0 DO
        s := s * 2.0;
        k := k - 1;
    END_WHILE;
    WHILE k < 0 DO
        s := s * 0.5;
        k := k + 1;
    END_WHILE;
    F_AtcSqrt := s;
END_FUNCTION

// F_AtcPow — B^E. B>0: exp(E*ln B). B=0: 0. B<0: defined only for
// integral |E| <= 64 (returns sign-adjusted product, else 0).
FUNCTION F_AtcPow : LREAL
VAR_INPUT
    B : LREAL; // base — negative bases only work for integral exponents up to 64
    E : LREAL; // exponent
END_VAR
VAR
    i : DINT;
    n : DINT;
    s : LREAL;
END_VAR
    IF B > 0.0 THEN
        F_AtcPow := F_AtcExp(E * F_AtcLn(B));
        RETURN;
    END_IF;
    IF B = 0.0 THEN
        F_AtcPow := 0.0;
        RETURN;
    END_IF;
    IF E <> DINT_TO_LREAL(TRUNC(E)) OR E > 64.0 OR E < -64.0 THEN
        F_AtcPow := 0.0;
        RETURN;
    END_IF;
    n := TRUNC(E);
    s := 1.0;
    IF n >= 0 THEN
        i := n;
        WHILE i > 0 DO
            s := s * (-B);
            i := i - 1;
        END_WHILE;
    ELSE
        i := -n;
        WHILE i > 0 DO
            s := s / (-B);
            i := i - 1;
        END_WHILE;
    END_IF;
    F_AtcPow := s;
END_FUNCTION

// ============================ signal ============================

// FB_AtcPt1 — first-order lag filter (sensor smoothing).
//   Out <- Out + (In - Out) * Ts/(Tf + Ts); Tf=0 passes through.
FUNCTION_BLOCK FB_AtcPt1
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    In : LREAL; // input signal to smooth
    Tf : LREAL;            // filter time constant (s); 0 = bypass
    CycleTime : LREAL; // scan period in seconds — all block timing derives from it
    Reset : BOOL;          // Reset -> Out := In
END_VAR
VAR_OUTPUT
    Done : BOOL; // TRUE while the block ran this scan
    Out : LREAL; // first-order-lagged output
END_VAR
    Done := FALSE;
    IF Reset THEN
        Out := In;
    END_IF;
    IF Execute AND CycleTime > 0.0 THEN
        IF Tf > 0.0 THEN
            Out := Out + (In - Out) * (CycleTime / (Tf + CycleTime));
        ELSE
            Out := In;
        END_IF;
        Done := TRUE;
    END_IF;
END_FUNCTION_BLOCK

// FB_AtcRateLim — slew-rate limiter: Out approaches In at |Rate|
// units/s (Rate<=0 = bypass).
FUNCTION_BLOCK FB_AtcRateLim
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    In : LREAL; // input signal to slew-limit
    Rate : LREAL;          // max |dOut/dt| (units/s); 0 = bypass
    CycleTime : LREAL; // scan period in seconds — all block timing derives from it
    Reset : BOOL;          // Reset -> Out := In
END_VAR
VAR_OUTPUT
    Done : BOOL; // TRUE while the block ran this scan
    Out : LREAL; // output approaching In at |Rate| units per second
END_VAR
VAR
    d : LREAL;
    m : LREAL;
END_VAR
    Done := FALSE;
    IF Reset THEN
        Out := In;
    END_IF;
    IF Execute AND CycleTime > 0.0 THEN
        IF Rate > 0.0 THEN
            d := In - Out;
            m := Rate * CycleTime;
            IF d > m THEN d := m; END_IF;
            IF d < -m THEN d := -m; END_IF;
            Out := Out + d;
        ELSE
            Out := In;
        END_IF;
        Done := TRUE;
    END_IF;
END_FUNCTION_BLOCK

// FB_AtcPwm — time-proportioning output: duty % -> BOOL pulse of
// period Period (s). MinOn clamps very short pulses to 0.
FUNCTION_BLOCK FB_AtcPwm
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    Duty : LREAL;          // 0..100 %
    Period : LREAL;        // PWM period (s) > 0
    MinOn : LREAL;         // min on-time (s); pulses shorter -> off
    CycleTime : LREAL; // scan period in seconds — all block timing derives from it
    Reset : BOOL; // TRUE clears the internal state and restarts bumplessly
END_VAR
VAR_OUTPUT
    Done : BOOL; // TRUE while the block ran this scan
    Q : BOOL; // time-proportioned pulse output with period Period
    Ton : LREAL;           // on-time this period (s)
END_VAR
VAR
    t : LREAL;
    d : LREAL;
END_VAR
    Done := FALSE;
    IF Reset THEN
        t := 0.0;
        Q := FALSE;
    END_IF;
    IF Execute AND CycleTime > 0.0 AND Period > 0.0 THEN
        d := Duty;
        IF d < 0.0 THEN d := 0.0; END_IF;
        IF d > 100.0 THEN d := 100.0; END_IF;
        t := t + CycleTime;
        IF t >= Period THEN t := t - Period; END_IF;
        Ton := Period * d / 100.0;
        IF Ton < MinOn THEN
            Q := FALSE;
        ELSE
            Q := t < Ton;
        END_IF;
        Done := TRUE;
    END_IF;
END_FUNCTION_BLOCK

// FB_AtcHeatCool — split-range: U in [-100,100] -> Heat% = max(U,0),
// Cool% = max(-U,0)*CoolGain, with symmetric dead zone |U| < DeadZone.
FUNCTION_BLOCK FB_AtcHeatCool
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    U : LREAL;             // -100..100
    DeadZone : LREAL;      // |U| below this -> both outputs 0
    CoolGain : LREAL;      // cool channel scaling (default 1.0)
END_VAR
VAR_OUTPUT
    Done : BOOL; // TRUE while the block ran this scan
    Heat : LREAL;          // 0..100
    Cool : LREAL;          // 0..100
END_VAR
VAR
    dz : LREAL;
    cg : LREAL;
    uc : LREAL;
END_VAR
    Done := FALSE;
    IF Execute THEN
        dz := DeadZone;
        IF dz < 0.0 THEN dz := 0.0; END_IF;
        cg := CoolGain;
        IF cg <= 0.0 THEN cg := 1.0; END_IF;
        uc := U;
        IF uc > 100.0 THEN uc := 100.0; END_IF;
        IF uc < -100.0 THEN uc := -100.0; END_IF;
        IF uc > dz THEN
            Heat := uc - dz;
            Cool := 0.0;
        ELSIF uc < -dz THEN
            Heat := 0.0;
            Cool := (-uc - dz) * cg;
            IF Cool > 100.0 THEN Cool := 100.0; END_IF;
        ELSE
            Heat := 0.0;
            Cool := 0.0;
        END_IF;
        Done := TRUE;
    END_IF;
END_FUNCTION_BLOCK

// ============================ classic ============================

// FB_AtcPid — positional PID with setpoint weighting, filtered
// derivative on measurement, back-calculation anti-windup, output
// slew limit, deadband, tracking and manual modes.
//
//   e    = SP - PV (through Deadband)
//   u    = Kp*(B*SP - PV) + iTerm + dF + FFwd
//   iTerm'= iTerm + Kp*e*Ts/Tn           (Tn<=0 or HoldI -> frozen)
//   dF   = PT1-filtered Kp*Tv/Ts * (C*SP - PV - prev)
// On output clamp or slew clip the integrator is back-calculated so
// u == uSat. TrackEn forces u = TrackVal; ManEn forces u = ManOut —
// both with bumpless return (integrator is preloaded every scan).
FUNCTION_BLOCK FB_AtcPid
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    Setpoint : LREAL; // setpoint — the target value
    Actual : LREAL; // process value — the measured input
    Kp : LREAL; // proportional gain
    Tn : LREAL;            // integral time (s); 0 = no I
    Tv : LREAL;            // derivative time (s); 0 = no D
    TfD : LREAL;           // D filter time (s); 0 -> Tv/10
    B : LREAL;             // SP weight on P (0..1; init 1.0)
    C : LREAL;             // SP weight on D (usually 0)
    FFwd : LREAL;          // feedforward added to u
    OutMin : LREAL; // output lower clamp
    OutMax : LREAL; // output upper clamp
    RateLim : LREAL;       // max |du/dt| (out/s); 0 = off
    Deadband : LREAL;      // |er| below this counts as 0
    HoldI : BOOL;          // freeze integration (cascade inner limit)
    TrackEn : BOOL;        // force u = TrackVal (bumpless)
    TrackVal : LREAL; // output value forced while TrackEn (external override)
    ManEn : BOOL;          // manual mode: u = ManOut
    ManOut : LREAL; // manual output value used while ManEn
    CycleTime : LREAL; // scan period in seconds — all block timing derives from it
    Reset : BOOL; // TRUE clears the internal state and restarts bumplessly
    InitB : BOOL;          // set TRUE once to re-apply B/C defaults
END_VAR
VAR_OUTPUT
    Done : BOOL; // TRUE while the block ran this scan
    Out : LREAL; // controller output, clamped to OutMin..OutMax
    E : LREAL; // control error setpoint - actual
    PTerm : LREAL; // proportional contribution to the output — diagnostics
    ITerm : LREAL; // integral contribution — diagnostics/anti-windup insight
    DTerm : LREAL; // derivative contribution — diagnostics
    AtLimit : BOOL;        // output sat at a bound or slew-limited
    Err : BOOL; // error flag — invalid parameters or state
    ErrId : INT;           // 1: CycleTime<=0  2: OutMin>=OutMax
END_VAR
VAR
    iAcc : LREAL;   // integrator accumulator (mirrored to ITerm)
    df : LREAL;
    prevMd : LREAL;
    prevOut : LREAL;
    init : BOOL;
    er : LREAL;
    p : LREAL;
    draw : LREAL;
    md : LREAL;
    tfW : LREAL;
    u : LREAL;
    uu : LREAL;
    m : LREAL;
    bw : LREAL;
    cw : LREAL;
END_VAR
    Done := FALSE;
    Err := FALSE;
    ErrId := 0;
    IF Reset THEN
        iAcc := 0.0;
        df := 0.0;
        prevMd := 0.0;
        prevOut := 0.0;
        init := FALSE;
    END_IF;
    // defaults applied on first run (or InitB): B=1, C=0
    IF NOT init OR InitB THEN
        IF B = 0.0 AND C = 0.0 THEN B := 1.0; END_IF;
        prevMd := C * Setpoint - Actual;
        prevOut := Out;
        init := TRUE;
    END_IF;
    IF Execute THEN
        IF CycleTime <= 0.0 THEN
            Err := TRUE; ErrId := 1;
        ELSIF OutMin >= OutMax THEN
            Err := TRUE; ErrId := 2;
        ELSE
            er := Setpoint - Actual;
            IF er > -Deadband AND er < Deadband THEN er := 0.0; END_IF;
            bw := B; cw := C;
            IF bw < 0.0 THEN bw := 0.0; END_IF;
            IF bw > 1.0 THEN bw := 1.0; END_IF;
            IF cw < 0.0 THEN cw := 0.0; END_IF;
            IF cw > 1.0 THEN cw := 1.0; END_IF;
            p := Kp * (bw * Setpoint - Actual);
            // derivative on (cw*SP - PV), PT1-filtered
            md := cw * Setpoint - Actual;
            IF Tv > 0.0 THEN
                tfW := TfD;
                IF tfW <= 0.0 THEN tfW := Tv * 0.1; END_IF;
                draw := Kp * Tv * (md - prevMd) / CycleTime;
                df := df + (draw - df) *
                            (CycleTime / (tfW + CycleTime));
            ELSE
                df := 0.0;
            END_IF;
            prevMd := md;
            // integrator (contribution form: holds Kp*int_e/Tn)
            IF Tn > 0.0 AND NOT HoldI THEN
                iAcc := iAcc + Kp * er * CycleTime / Tn;
            END_IF;
            u := p + iAcc + df + FFwd;
            IF TrackEn THEN
                u := TrackVal;
                iAcc := u - p - df - FFwd;
            ELSIF ManEn THEN
                u := ManOut;
                iAcc := u - p - df - FFwd;
            ELSE
                // clamp + back-calculate anti-reset windup
                uu := u;
                IF u > OutMax THEN u := OutMax; END_IF;
                IF u < OutMin THEN u := OutMin; END_IF;
                AtLimit := u <> uu;
                IF uu <> u THEN
                    iAcc := iAcc - (uu - u);
                END_IF;
                // slew limit (+ back-calc on the clipped amount)
                IF RateLim > 0.0 THEN
                    m := RateLim * CycleTime;
                    uu := u;
                    IF u - prevOut > m THEN u := prevOut + m; END_IF;
                    IF u - prevOut < -m THEN u := prevOut - m; END_IF;
                    IF uu <> u THEN
                        iAcc := iAcc - (uu - u);
                        AtLimit := TRUE;
                    END_IF;
                END_IF;
            END_IF;
            prevOut := u;
            Out := u;
            E := Setpoint - Actual;
            PTerm := p;
            ITerm := iAcc;
            DTerm := df;
            Done := TRUE;
        END_IF;
    END_IF;
END_FUNCTION_BLOCK

// FB_AtcCascadePid — master/slave cascade: outer (process) loop
// produces the inner loop's setpoint; inner loop drives the actuator
// (e.g. outer = product temp, inner = heater temp, Out = heater %).
// The outer output is clamped to InnerSpMin/Max; while the inner loop
// sits at a limit the outer integrator is held via HoldI.
FUNCTION_BLOCK FB_AtcCascadePid
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    Setpoint : LREAL;      // process (outer) target
    PvOuter : LREAL;       // process temperature
    PvInner : LREAL;       // heater/actuator temperature
    KpO : LREAL; // outer-loop proportional gain
    TnO : LREAL; // outer-loop integral time in seconds
    TvO : LREAL; // outer-loop derivative time in seconds
    KpI : LREAL; // inner-loop proportional gain
    TnI : LREAL; // inner-loop integral time in seconds
    TvI : LREAL; // inner-loop derivative time in seconds
    InnerSpMin : LREAL;    // clamp for outer-produced inner SP
    InnerSpMax : LREAL; // upper clamp of the inner setpoint the outer loop may request
    OutMin : LREAL;        // inner (actuator) output limits
    OutMax : LREAL; // output upper clamp
    ManEn : BOOL; // TRUE forces the output to ManOut (bumpless return to auto)
    ManOut : LREAL; // manual output value used while ManEn
    CycleTime : LREAL; // scan period in seconds — all block timing derives from it
    Reset : BOOL; // TRUE clears the internal state and restarts bumplessly
END_VAR
VAR_OUTPUT
    Done : BOOL; // TRUE while the block ran this scan
    Out : LREAL; // controller output — drives the inner-loop actuator
    InnerSp : LREAL; // inner-loop setpoint currently requested by the outer loop
    E : LREAL; // control error setpoint - actual
END_VAR
VAR
    outer : FB_AtcPid;
    inner : FB_AtcPid;
    isp : LREAL;
END_VAR
    Done := FALSE;
    IF Reset THEN
        outer(Execute := FALSE, Reset := TRUE);
        inner(Execute := FALSE, Reset := TRUE);
        isp := PvInner;
    END_IF;
    IF Execute AND CycleTime > 0.0 THEN
        outer(Execute := TRUE, Reset := FALSE,
              Setpoint := Setpoint, Actual := PvOuter,
              Kp := KpO, Tn := TnO, Tv := TvO, TfD := 0.0,
              B := 1.0, C := 0.0, FFwd := 0.0,
              OutMin := InnerSpMin, OutMax := InnerSpMax,
              RateLim := 0.0, Deadband := 0.0,
              HoldI := inner.AtLimit,
              TrackEn := FALSE, TrackVal := 0.0,
              ManEn := FALSE, ManOut := 0.0,
              CycleTime := CycleTime);
        isp := outer.Out;
        IF isp < InnerSpMin THEN isp := InnerSpMin; END_IF;
        IF isp > InnerSpMax THEN isp := InnerSpMax; END_IF;
        inner(Execute := TRUE, Reset := FALSE,
              Setpoint := isp, Actual := PvInner,
              Kp := KpI, Tn := TnI, Tv := TvI, TfD := 0.0,
              B := 1.0, C := 0.0, FFwd := 0.0,
              OutMin := OutMin, OutMax := OutMax,
              RateLim := 0.0, Deadband := 0.0,
              HoldI := FALSE,
              TrackEn := FALSE, TrackVal := 0.0,
              ManEn := ManEn, ManOut := ManOut,
              CycleTime := CycleTime);
        Out := inner.Out;
        InnerSp := isp;
        E := outer.E;
        Done := TRUE;
    END_IF;
END_FUNCTION_BLOCK

// FB_AtcSmith — Smith predictor for dead-time-dominant loops.
// A first-order model (ModelK, ModelT) runs in parallel with the
// plant; the controller sees (SP - PV) + (xNoDelay - xDelayed), so
// the PID acts on the undelayed model correction. The internal
// FB_AtcPid provides all limiting/manual semantics.
// ModelDt is realized by a 128-deep ring of model states; the delay
// is rounded to whole scans, max 127*CycleTime.
FUNCTION_BLOCK FB_AtcSmith
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    Setpoint : LREAL; // setpoint — the target value
    Actual : LREAL; // process value — the measured input
    Kp : LREAL; // proportional gain
    Tn : LREAL; // integral time in seconds — 0 disables the I term
    Tv : LREAL; // derivative time in seconds — 0 disables the D term
    ModelK : LREAL;        // process gain (pv per out-unit)
    ModelT : LREAL;        // process lag (s)
    ModelDt : LREAL;       // dead time (s)
    OutMin : LREAL; // output lower clamp
    OutMax : LREAL; // output upper clamp
    ManEn : BOOL; // TRUE forces the output to ManOut (bumpless return to auto)
    ManOut : LREAL; // manual output value used while ManEn
    CycleTime : LREAL; // scan period in seconds — all block timing derives from it
    Reset : BOOL; // TRUE clears the internal state and restarts bumplessly
END_VAR
VAR_OUTPUT
    Done : BOOL; // TRUE while the block ran this scan
    Out : LREAL; // controller output, clamped to OutMin..OutMax
    E : LREAL;             // compensated error fed to the PID
    Err : BOOL; // error flag — invalid parameters or state
END_VAR
VAR
    pid : FB_AtcPid;
    dl : ARRAY[0..127] OF LREAL;
    head : DINT;
    n : DINT;
    i : DINT;
    x1 : LREAL;
    xd : LREAL;
    speff : LREAL;
END_VAR
    Done := FALSE;
    Err := FALSE;
    IF Reset THEN
        pid(Execute := FALSE, Reset := TRUE);
        FOR i := 0 TO 127 DO dl[i] := 0.0; END_FOR;
        head := 0;
        x1 := 0.0;
    END_IF;
    IF Execute THEN
        IF CycleTime <= 0.0 OR ModelT <= 0.0 THEN
            Err := TRUE;
        ELSE
            // undelayed first-order model on the last output
            x1 := x1 + (ModelK * Out - x1) *
                       (CycleTime / (ModelT + CycleTime));
            // push into ring; delayed value is n slots back
            dl[head] := x1;
            n := TRUNC(ModelDt / CycleTime + 0.5);
            IF n < 0 THEN n := 0; END_IF;
            IF n > 127 THEN n := 127; END_IF;
            i := head - n;
            IF i < 0 THEN i := i + 128; END_IF;
            xd := dl[i];
            head := head + 1;
            IF head >= 128 THEN head := 0; END_IF;
            speff := Setpoint + (x1 - xd);
            pid(Execute := TRUE, Reset := FALSE,
                Setpoint := speff, Actual := Actual,
                Kp := Kp, Tn := Tn, Tv := Tv, TfD := 0.0,
                B := 1.0, C := 0.0, FFwd := 0.0,
                OutMin := OutMin, OutMax := OutMax,
                RateLim := 0.0, Deadband := 0.0,
                HoldI := FALSE,
                TrackEn := FALSE, TrackVal := 0.0,
                ManEn := ManEn, ManOut := ManOut,
                CycleTime := CycleTime);
            Out := pid.Out;
            E := speff - Actual;
            Done := TRUE;
        END_IF;
    END_IF;
END_FUNCTION_BLOCK

// ============================ state-space ============================

// FB_AtcLqr — discrete LQR servo: u = Nref*SP - K1*x1 - K2*x2
//             + Ki*xi + FFwd,   xi' = xi + (SP - PV)*Ts.
// x1 is the measured output (Actual); x2 is the second plant state —
// wire a measured heater temperature here, or the estimated state
// from FB_AtcLqg.X2. Gains come from FB_AtcLqrTune (or hand). On
// clamp the integral state is back-calculated. Sign convention: Ki
// is positive for a self-regulating heating process.
FUNCTION_BLOCK FB_AtcLqr
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    Setpoint : LREAL; // setpoint — the target value
    Actual : LREAL;        // x1: measured process temperature
    X2 : LREAL;            // second plant state (measured/estimated)
    K1 : LREAL; // state-feedback gain for x1 (from FB_AtcLqrTune)
    K2 : LREAL; // state-feedback gain for x2 (from FB_AtcLqrTune)
    Ki : LREAL; // integral gain — positive for a self-regulating heating process
    Nref : LREAL;          // setpoint precomp (usually small/0)
    FFwd : LREAL; // feedforward gain — scales the setpoint feedforward path
    OutMin : LREAL; // output lower clamp
    OutMax : LREAL; // output upper clamp
    RateLim : LREAL; // output slew limit in units/s — 0 disables
    ManEn : BOOL; // TRUE forces the output to ManOut (bumpless return to auto)
    ManOut : LREAL; // manual output value used while ManEn
    CycleTime : LREAL; // scan period in seconds — all block timing derives from it
    Reset : BOOL; // TRUE clears the internal state and restarts bumplessly
END_VAR
VAR_OUTPUT
    Done : BOOL; // TRUE while the block ran this scan
    Out : LREAL; // controller output, clamped to OutMin..OutMax
    E : LREAL; // control error setpoint - actual
    Xi : LREAL; // integral state — diagnostics
    AtLimit : BOOL; // TRUE while the output sits at a clamp or slew limit
    Err : BOOL; // error flag — invalid parameters or state
END_VAR
VAR
    prevOut : LREAL;
    u : LREAL;
    uu : LREAL;
    m : LREAL;
END_VAR
    Done := FALSE;
    Err := FALSE;
    IF Reset THEN
        Xi := 0.0;
        prevOut := 0.0;
    END_IF;
    IF Execute THEN
        IF CycleTime <= 0.0 THEN
            Err := TRUE;
        ELSE
            E := Setpoint - Actual;
            IF ManEn THEN
                u := ManOut;
                Xi := u - Nref * Setpoint + K1 * Actual +
                      K2 * X2 - FFwd;
                IF Ki <> 0.0 THEN Xi := Xi / Ki; END_IF;
            ELSE
                Xi := Xi + E * CycleTime;
                u := Nref * Setpoint - K1 * Actual - K2 * X2 +
                     Ki * Xi + FFwd;
                uu := u;
                IF u > OutMax THEN u := OutMax; END_IF;
                IF u < OutMin THEN u := OutMin; END_IF;
                AtLimit := u <> uu;
                IF uu <> u AND Ki <> 0.0 THEN
                    Xi := Xi - (uu - u) / Ki;
                END_IF;
                IF RateLim > 0.0 THEN
                    m := RateLim * CycleTime;
                    uu := u;
                    IF u - prevOut > m THEN u := prevOut + m; END_IF;
                    IF u - prevOut < -m THEN u := prevOut - m; END_IF;
                    IF uu <> u THEN
                        AtLimit := TRUE;
                        IF Ki <> 0.0 THEN Xi := Xi - (uu - u) / Ki; END_IF;
                    END_IF;
                END_IF;
            END_IF;
            prevOut := u;
            Out := u;
            Done := TRUE;
        END_IF;
    END_IF;
END_FUNCTION_BLOCK

// FB_AtcLqg — LQR law on Kalman-filtered state estimates.
// Plant model (discrete, from FB_AtcModel2s or hand):
//   x+ = A x + B u,   y = x1 (+noise)
// each scan: xp = A*xh + B*u_prev; innov = PV - xp1;
//            xh = xp + L*innov;  u = Nref*SP - K1*xh1 - K2*xh2 + Ki*xi.
// L1/L2 are the steady-state filter gains (FB_AtcKalmanTune);
// K1/K2/Ki the LQR gains (FB_AtcLqrTune).
FUNCTION_BLOCK FB_AtcLqg
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    Setpoint : LREAL; // setpoint — the target value
    Actual : LREAL; // process value — the measured input
    A11 : LREAL; // plant model matrix entry A(1,1) — from FB_AtcModel2s
    A12 : LREAL; // plant model matrix entry A(1,2)
    A21 : LREAL; // plant model matrix entry A(2,1)
    A22 : LREAL; // plant model matrix entry A(2,2)
    B1 : LREAL; // plant model input gain B(1)
    B2 : LREAL; // plant model input gain B(2)
    L1 : LREAL;            // Kalman gains
    L2 : LREAL; // Kalman filter gain L2 — from FB_AtcKalmanTune
    K1 : LREAL;            // LQR gains
    K2 : LREAL; // LQR state-feedback gain for x2 — from FB_AtcLqrTune
    Ki : LREAL; // integral gain — positive for heating
    Nref : LREAL; // setpoint prefilter gain — steady-state tracking scaling
    FFwd : LREAL; // feedforward gain
    OutMin : LREAL; // output lower clamp
    OutMax : LREAL; // output upper clamp
    ManEn : BOOL; // TRUE forces the output to ManOut (bumpless return to auto)
    ManOut : LREAL; // manual output value used while ManEn
    CycleTime : LREAL; // scan period in seconds — all block timing derives from it
    Reset : BOOL; // TRUE clears the internal state and restarts bumplessly
END_VAR
VAR_OUTPUT
    Done : BOOL; // TRUE while the block ran this scan
    Out : LREAL; // controller output, clamped to OutMin..OutMax
    E : LREAL; // control error setpoint - actual
    X1 : LREAL;            // estimated states (x1 ~= filtered PV)
    X2 : LREAL; // estimated second plant state — feeds FB_AtcLqr
    Xi : LREAL; // integral state — diagnostics
    AtLimit : BOOL; // TRUE while the output sits at a clamp
    Err : BOOL; // error flag — invalid parameters or state
END_VAR
VAR
    xh1 : LREAL;
    xh2 : LREAL;
    xp1 : LREAL;
    xp2 : LREAL;
    inno : LREAL;
    u : LREAL;
    uu : LREAL;
    first : BOOL;
END_VAR
    Done := FALSE;
    Err := FALSE;
    IF Reset THEN
        xh1 := 0.0;
        xh2 := 0.0;
        Xi := 0.0;
        first := TRUE;
    END_IF;
    IF Execute THEN
        IF CycleTime <= 0.0 THEN
            Err := TRUE;
        ELSE
            IF first THEN
                xh1 := Actual;
                first := FALSE;
            END_IF;
            // predict with last scan's output, then correct by PV
            xp1 := A11 * xh1 + A12 * xh2 + B1 * Out;
            xp2 := A21 * xh1 + A22 * xh2 + B2 * Out;
            inno := Actual - xp1;
            xh1 := xp1 + L1 * inno;
            xh2 := xp2 + L2 * inno;
            E := Setpoint - Actual;
            IF ManEn THEN
                u := ManOut;
                Xi := u - Nref * Setpoint + K1 * xh1 +
                      K2 * xh2 - FFwd;
                IF Ki <> 0.0 THEN Xi := Xi / Ki; END_IF;
            ELSE
                Xi := Xi + E * CycleTime;
                u := Nref * Setpoint - K1 * xh1 - K2 * xh2 +
                     Ki * Xi + FFwd;
                uu := u;
                IF u > OutMax THEN u := OutMax; END_IF;
                IF u < OutMin THEN u := OutMin; END_IF;
                AtLimit := u <> uu;
                IF uu <> u AND Ki <> 0.0 THEN
                    Xi := Xi - (uu - u) / Ki;
                END_IF;
            END_IF;
            Out := u;
            X1 := xh1;
            X2 := xh2;
            Done := TRUE;
        END_IF;
    END_IF;
END_FUNCTION_BLOCK

// FB_AtcModel2s — FOPDT process (K, Tau, Theta) -> discrete 2-state
// series-lag model used by FB_AtcLqrTune/FB_AtcKalmanTune/FB_AtcLqg:
//   heater/sensor lag TauH (+ dead time folded in) drives the main
//   process lag Tau:
//   A = [[a1, 1-a1],[0, a2]]   B = [[0],[K*(1-a2)]]   C = [1, 0]
//   a1 = exp(-Ts/Tau), a2 = exp(-Ts/(TauH + Theta))
// Dead time is approximated by slowing the first lag — accurate
// enough for Theta <~ Tau; for dead-time-dominant loops use
// FB_AtcSmith instead. Ts = control cycle (s).
FUNCTION_BLOCK FB_AtcModel2s
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    K : LREAL;             // process gain (deg per out-unit)
    Tau : LREAL;           // main lag (s)
    Theta : LREAL;         // dead time (s)
    TauH : LREAL;          // heater/sensor lag (s); 0 -> 0.1*Tau
    Ts : LREAL;            // discretization step (s) = CycleTime
END_VAR
VAR_OUTPUT
    Done : BOOL; // TRUE while the block ran this scan
    Err : BOOL; // error flag — invalid parameters or state
    A11 : LREAL; // discrete model matrix entry A(1,1) — feed to the LQG/LQR blocks
    A12 : LREAL; // discrete model matrix entry A(1,2)
    A21 : LREAL; // discrete model matrix entry A(2,1)
    A22 : LREAL; // discrete model matrix entry A(2,2)
    B1 : LREAL; // discrete model input gain B(1)
    B2 : LREAL; // discrete model input gain B(2)
END_VAR
VAR
    th : LREAL;
    t1 : LREAL;
    a1 : LREAL;
    a2 : LREAL;
END_VAR
    Done := FALSE;
    Err := FALSE;
    IF Execute THEN
        IF K = 0.0 OR Tau <= 0.0 OR Ts <= 0.0 THEN
            Err := TRUE;
        ELSE
            th := TauH;
            IF th <= 0.0 THEN th := 0.1 * Tau; END_IF;
            th := th + Theta;
            IF th < 0.001 * Ts THEN th := 0.001 * Ts; END_IF;
            t1 := Tau;
            IF t1 < 0.001 * Ts THEN t1 := 0.001 * Ts; END_IF;
            a1 := F_AtcExp(-Ts / t1);
            a2 := F_AtcExp(-Ts / th);
            A11 := a1;
            A12 := 1.0 - a1;
            A21 := 0.0;
            A22 := a2;
            B1 := 0.0;
            B2 := K * (1.0 - a2);
            Done := TRUE;
        END_IF;
    END_IF;
END_FUNCTION_BLOCK

// ============================ solvers ============================

// FB_AtcDare3 — internal 3x3 discrete algebraic Riccati solver.
//   P = A'PA - A'PB (R + B'PB)^-1 B'PA + Q,  K = (R+B'PB)^-1 B'PA
// Solved by Kleinman (Newton) iteration: each step solves the
// discrete Lyapunov equation (A-BK)'P(A-BK) - P = -(Q + K'RK) by
// matrix squaring (G <- G + W'GW; W <- W*W). Squaring converges in
// ~32 steps even for closed-loop poles arbitrarily close to 1, and
// Kleinman converges quadratically (~10 steps). Plain fixed-point
// iteration on P is not used: it converges linearly at the open-loop
// spectral radius and needs O(1e4) iterations for servo models whose
// integrator adds a pole at exactly 1. Deterministic: <= 60 outer
// steps x <= 40 squarings of 3x3 multiplies (~200 kflop worst case).
FUNCTION_BLOCK FB_AtcDare3
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    A1 : LREAL;            // row-major A(1,1) of the padded 3x3 system
    A2 : LREAL;            // row-major A(1,2)
    A3 : LREAL;            // row-major A(1,3)
    A4 : LREAL;            // row-major A(2,1) of the padded 3x3 system
    A5 : LREAL;            // row-major A(2,2)
    A6 : LREAL;            // row-major A(2,3)
    A7 : LREAL;            // row-major A(3,1) of the padded 3x3 system
    A8 : LREAL;            // row-major A(3,2)
    A9 : LREAL;            // row-major A(3,3)
    B1 : LREAL;            // input vector entry B1
    B2 : LREAL;            // input vector entry B2
    B3 : LREAL;            // input vector entry B3
    Q11 : LREAL;           // state weighting entry Q(1,1), symmetric — larger penalizes deviation
    Q12 : LREAL;           // state weighting cross entry Q(1,2)
    Q13 : LREAL;           // state weighting cross entry Q(1,3)
    Q22 : LREAL;           // state weighting entry Q(2,2), symmetric — larger penalizes deviation
    Q23 : LREAL;           // state weighting cross entry Q(2,3)
    Q33 : LREAL;           // state weighting entry Q(3,3)
    R : LREAL;             // > 0
    MaxIter : DINT;        // Kleinman steps; 0 -> 30
    LyapIter : DINT;       // squaring depth; 0 -> 32
    Tol : LREAL;           // 0 -> 1e-10 (gain change)
END_VAR
VAR_OUTPUT
    Done : BOOL; // TRUE when the Riccati iteration completed — K/P outputs valid
    Err : BOOL; // error flag — invalid parameters or state
    Conv : BOOL; // TRUE when the iteration converged within tolerance
    K1 : LREAL; // Riccati gain result K1
    K2 : LREAL; // Riccati gain result K2
    K3 : LREAL; // Riccati gain result K3
    P1 : LREAL;            // row-major Riccati solution entry P(1,1) — diagnostics
    P2 : LREAL;            // Riccati solution entry P(1,2)
    P3 : LREAL;            // Riccati solution entry P(1,3)
    P4 : LREAL;            // row-major Riccati solution entry P(2,1) — diagnostics
    P5 : LREAL;            // Riccati solution entry P(2,2)
    P6 : LREAL;            // Riccati solution entry P(2,3)
    P7 : LREAL;            // row-major Riccati solution entry P(3,1) — diagnostics
    P8 : LREAL;            // Riccati solution entry P(3,2)
    P9 : LREAL;            // Riccati solution entry P(3,3)
    Iter : DINT; // iterations used — diagnostics
END_VAR
VAR
    last : BOOL;
    a : ARRAY[0..8] OF LREAL;
    b : ARRAY[0..2] OF LREAL;
    q : ARRAY[0..8] OF LREAL;
    ac : ARRAY[0..8] OF LREAL;
    g : ARRAY[0..8] OF LREAL;
    w : ARRAY[0..8] OF LREAL;
    t : ARRAY[0..8] OF LREAL;
    kg : ARRAY[0..2] OF LREAL;
    kn : ARRAY[0..2] OF LREAL;
    s : LREAL;
    mx : LREAL;
    kmx : LREAL;
    tlv : LREAL;
    wmx : LREAL;
    mi : DINT;
    lit : DINT;
    it : DINT;
    li : DINT;
    ri : DINT;
    cc : DINT;
    kk : DINT;
END_VAR
    IF Execute AND NOT last THEN
        Done := FALSE;
        Err := FALSE;
        Conv := FALSE;
        Iter := 0;
        IF R <= 0.0 THEN
            Err := TRUE;
        ELSE
            a[0] := A1; a[1] := A2; a[2] := A3;
            a[3] := A4; a[4] := A5; a[5] := A6;
            a[6] := A7; a[7] := A8; a[8] := A9;
            b[0] := B1; b[1] := B2; b[2] := B3;
            FOR ri := 0 TO 8 DO q[ri] := 0.0; END_FOR;
            q[0] := Q11; q[1] := Q12; q[2] := Q13;
            q[3] := Q12; q[4] := Q22; q[5] := Q23;
            q[6] := Q13; q[7] := Q23; q[8] := Q33;
            mi := MaxIter;
            IF mi <= 0 THEN mi := 30; END_IF;
            IF mi > 60 THEN mi := 60; END_IF;
            lit := LyapIter;
            IF lit <= 0 THEN lit := 32; END_IF;
            IF lit > 40 THEN lit := 40; END_IF;
            tlv := Tol;
            IF tlv <= 0.0 THEN tlv := 1.0e-10; END_IF;
            // seed gain kg = (R + B'QB)^-1 B'QA
            s := R;
            FOR ri := 0 TO 2 DO
                FOR cc := 0 TO 2 DO
                    s := s + b[ri] * q[ri * 3 + cc] * b[cc];
                END_FOR;
            END_FOR;
            IF s <= 0.0 THEN
                Err := TRUE;
            ELSE
                FOR cc := 0 TO 2 DO
                    kn[cc] := 0.0;
                    FOR ri := 0 TO 2 DO
                        FOR kk := 0 TO 2 DO
                            kn[cc] := kn[cc] + b[ri] *
                                      q[ri * 3 + kk] * a[kk * 3 + cc];
                        END_FOR;
                    END_FOR;
                    kg[cc] := kn[cc] / s;
                END_FOR;
                // Kleinman iterations
                FOR it := 1 TO mi DO
                    // Ac = A - B*kg ; G = Q + kg'R kg ; W = Ac
                    FOR ri := 0 TO 2 DO
                        FOR cc := 0 TO 2 DO
                            ac[ri * 3 + cc] := a[ri * 3 + cc] -
                                               b[ri] * kg[cc];
                            g[ri * 3 + cc] := q[ri * 3 + cc] +
                                              R * kg[ri] * kg[cc];
                            w[ri * 3 + cc] := ac[ri * 3 + cc];
                        END_FOR;
                    END_FOR;
                    // Lyapunov solve via squaring:
                    //   G += W'GW ; W = W*W  ->  G = sum W'^i M W^i
                    FOR li := 1 TO lit DO
                        FOR ri := 0 TO 2 DO
                            FOR cc := 0 TO 2 DO
                                s := 0.0;
                                FOR kk := 0 TO 2 DO
                                    s := s + g[ri * 3 + kk] *
                                         w[kk * 3 + cc];
                                END_FOR;
                                t[ri * 3 + cc] := s;
                            END_FOR;
                        END_FOR;
                        FOR ri := 0 TO 2 DO
                            FOR cc := 0 TO 2 DO
                                s := 0.0;
                                FOR kk := 0 TO 2 DO
                                    s := s + w[kk * 3 + ri] *
                                         t[kk * 3 + cc];
                                END_FOR;
                                g[ri * 3 + cc] := g[ri * 3 + cc] + s;
                            END_FOR;
                        END_FOR;
                        FOR ri := 0 TO 2 DO
                            FOR cc := 0 TO 2 DO
                                s := 0.0;
                                FOR kk := 0 TO 2 DO
                                    s := s + w[ri * 3 + kk] *
                                         w[kk * 3 + cc];
                                END_FOR;
                                t[ri * 3 + cc] := s;
                            END_FOR;
                        END_FOR;
                        wmx := 0.0;
                        FOR ri := 0 TO 8 DO
                            w[ri] := t[ri];
                            IF w[ri] < 0.0 THEN s := -w[ri];
                            ELSE s := w[ri]; END_IF;
                            IF s > wmx THEN wmx := s; END_IF;
                        END_FOR;
                        IF wmx < 1.0e-14 THEN li := lit; END_IF;
                    END_FOR;
                    // kn = (R + B'GB)^-1 B'GA
                    s := R;
                    FOR ri := 0 TO 2 DO
                        FOR cc := 0 TO 2 DO
                            s := s + b[ri] * g[ri * 3 + cc] * b[cc];
                        END_FOR;
                    END_FOR;
                    IF s <= 0.0 THEN
                        Err := TRUE;
                        it := mi;
                    ELSE
                        mx := 0.0;
                        kmx := 0.0;
                        FOR cc := 0 TO 2 DO
                            kn[cc] := 0.0;
                            FOR ri := 0 TO 2 DO
                                FOR kk := 0 TO 2 DO
                                    kn[cc] := kn[cc] + b[ri] *
                                        g[ri * 3 + kk] * a[kk * 3 + cc];
                                END_FOR;
                            END_FOR;
                            kn[cc] := kn[cc] / s;
                            IF kn[cc] - kg[cc] > mx THEN
                                mx := kn[cc] - kg[cc];
                            END_IF;
                            IF kg[cc] - kn[cc] > mx THEN
                                mx := kg[cc] - kn[cc];
                            END_IF;
                            IF kn[cc] > kmx THEN kmx := kn[cc]; END_IF;
                            IF -kn[cc] > kmx THEN kmx := -kn[cc]; END_IF;
                        END_FOR;
                        FOR cc := 0 TO 2 DO kg[cc] := kn[cc]; END_FOR;
                        Iter := it;
                        IF mx <= tlv * (1.0 + kmx) THEN
                            Conv := TRUE;
                            it := mi;
                        END_IF;
                    END_IF;
                END_FOR;
            END_IF;
            IF NOT Err THEN
                K1 := kg[0];
                K2 := kg[1];
                K3 := kg[2];
                P1 := g[0]; P2 := g[1]; P3 := g[2];
                P4 := g[3]; P5 := g[4]; P6 := g[5];
                P7 := g[6]; P8 := g[7]; P9 := g[8];
                Done := TRUE;
            END_IF;
        END_IF;
    END_IF;
    last := Execute;
END_FUNCTION_BLOCK

// FB_AtcLqrTune — servo-LQR gains from a discrete 2-state model via
// the 3x3 augmented DARE (FB_AtcDare3):
//   xa = [x1 x2 xi]', xi+ = xi + (r - y)*Ts  (y = x1)
//   Aa = [[A 0],[-Ts 0 1]], Ba = [[B],[0]], Q = diag(Q1,Q2,Qi)
// Output Ki is already negated to the FB_AtcLqr/FB_AtcLqg convention
// (u = Nref*SP - K1*x1 - K2*x2 + Ki*xi, Ki > 0 for heating).
// The solve runs in one scan on a rising Execute edge; Done stays
// set until the next edge. Conv = gain converged within Tol.
FUNCTION_BLOCK FB_AtcLqrTune
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    A11 : LREAL; // discrete model matrix entry A(1,1) — from FB_AtcModel2s
    A12 : LREAL; // discrete model matrix entry A(1,2)
    A21 : LREAL; // discrete model matrix entry A(2,1)
    A22 : LREAL; // discrete model matrix entry A(2,2)
    B1 : LREAL; // discrete model input gain B(1)
    B2 : LREAL; // discrete model input gain B(2)
    Q1 : LREAL;            // weight on tracking state x1
    Q2 : LREAL;            // weight on x2
    Qi : LREAL;            // weight on integral state (raises Ki)
    R : LREAL;             // weight on u (>0)
    Ts : LREAL;            // discretization step (s)
    MaxIter : DINT;        // 0 -> 30
    Tol : LREAL;           // 0 -> 1e-10
END_VAR
VAR_OUTPUT
    Done : BOOL; // TRUE when the gain solve completed — K1/K2/Ki valid
    Err : BOOL; // error flag — invalid parameters or state
    Conv : BOOL; // TRUE when the gain iteration converged within Tol
    K1 : LREAL; // LQR state gain for x1 — feed to FB_AtcLqr/Lqg
    K2 : LREAL; // LQR state gain for x2
    Ki : LREAL; // LQR integral gain — positive for heating
    Iter : DINT; // iterations used — diagnostics
END_VAR
VAR
    last : BOOL;
    sv : FB_AtcDare3;
END_VAR
    IF Execute AND NOT last THEN
        Done := FALSE;
        Err := FALSE;
        Conv := FALSE;
        IF R <= 0.0 OR Ts <= 0.0 THEN
            Err := TRUE;
        ELSE
            sv(Execute := TRUE,
               A1 := A11, A2 := A12, A3 := 0.0,
               A4 := A21, A5 := A22, A6 := 0.0,
               A7 := -Ts, A8 := 0.0, A9 := 1.0,
               B1 := B1, B2 := B2, B3 := 0.0,
               Q11 := Q1, Q12 := 0.0, Q13 := 0.0,
               Q22 := Q2, Q23 := 0.0, Q33 := Qi,
               R := R, MaxIter := MaxIter, LyapIter := 0,
               Tol := Tol);
            K1 := sv.K1;
            K2 := sv.K2;
            Ki := -sv.K3;
            Iter := sv.Iter;
            Conv := sv.Conv;
            Err := sv.Err;
            Done := sv.Done;
        END_IF;
    END_IF;
    last := Execute;
END_FUNCTION_BLOCK

// FB_AtcKalmanTune — steady-state 2-state Kalman gains via the
// predictor-form algebraic Riccati equation (C = [1 0]):
//   P = A P A' - A P C'(R + C P C')^-1 C P A' + Q
// which is the DARE on the dual pair (A', C'), solved by
// FB_AtcDare3 with the system padded to 3x3. The output is the
// filter-form gain L = P C' (C P C' + R)^-1 as applied by
// FB_AtcLqg:  xh = xp + L*(y - xp1).
FUNCTION_BLOCK FB_AtcKalmanTune
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    A11 : LREAL; // discrete model matrix entry A(1,1) — from FB_AtcModel2s
    A12 : LREAL; // discrete model matrix entry A(1,2)
    A21 : LREAL; // discrete model matrix entry A(2,1)
    A22 : LREAL; // discrete model matrix entry A(2,2)
    Q1 : LREAL;            // process noise on x1
    Q2 : LREAL;            // process noise on x2
    R : LREAL;             // measurement noise (>0)
    MaxIter : DINT;        // 0 -> 30
    Tol : LREAL;           // 0 -> 1e-10
END_VAR
VAR_OUTPUT
    Done : BOOL; // TRUE when the filter solve completed — L1/L2 valid
    Err : BOOL; // error flag — invalid parameters or state
    Conv : BOOL; // TRUE when the solve converged
    L1 : LREAL; // Kalman filter gain L1 — feed to FB_AtcLqg
    L2 : LREAL; // Kalman filter gain L2 — feed to FB_AtcLqg
    Iter : DINT; // iterations used — diagnostics
END_VAR
VAR
    last : BOOL;
    sv : FB_AtcDare3;
    s : LREAL;
END_VAR
    IF Execute AND NOT last THEN
        Done := FALSE;
        Err := FALSE;
        Conv := FALSE;
        IF R <= 0.0 THEN
            Err := TRUE;
        ELSE
            sv(Execute := TRUE,
               A1 := A11, A2 := A21, A3 := 0.0,
               A4 := A12, A5 := A22, A6 := 0.0,
               A7 := 0.0, A8 := 0.0, A9 := 0.0,
               B1 := 1.0, B2 := 0.0, B3 := 0.0,
               Q11 := Q1, Q12 := 0.0, Q13 := 0.0,
               Q22 := Q2, Q23 := 0.0, Q33 := 0.0,
               R := R, MaxIter := MaxIter, LyapIter := 0,
               Tol := Tol);
            Iter := sv.Iter;
            Conv := sv.Conv;
            Err := sv.Err;
            // filter gain L = P C' / (C P C' + R)
            s := sv.P1 + R;
            IF s <= 0.0 THEN
                Err := TRUE;
            ELSE
                L1 := sv.P1 / s;
                L2 := sv.P4 / s;
            END_IF;
            Done := sv.Done;
        END_IF;
    END_IF;
    last := Execute;
END_FUNCTION_BLOCK

// ============================ autotune ============================

// FB_AtcRelayTune — Astrom-Hagglund relay-feedback autotuner.
// Drives Out = MeanOut +/- RelayAmp with hysteresis Hyst around SP
// until sustained oscillation is measured, then applies a tuning
// rule to Ku = 4*RelayAmp/(pi*A), Tu = oscillation period:
//   TuneRule 0: ZN classic      Kp=.6Ku  Tn=.5Tu  Tv=.125Tu
//             1: ZN some-ovsh   Kp=.33Ku Tn=.5Tu  Tv=.333Tu
//             2: ZN no-ovsh     Kp=.2Ku  Tn=.5Tu  Tv=.333Tu
//             3: Tyreus-Luyben  Kp=.45Ku Tn=2.2Tu Tv=.159Tu
// The run needs MinCyc (default 3, max 6) consistent periods; Tu and
// A are averaged over the last two periods. Set Abort to bail early —
// Out then returns to MeanOut. On Done the loop can switch to
// FB_AtcPid with Kp/Tn/Tv (feed Out through FB_AtcRateLim for a
// bumpless handover if the relay mean differs from steady-state).
FUNCTION_BLOCK FB_AtcRelayTune
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    Setpoint : LREAL; // setpoint — the target value
    Actual : LREAL; // process value — the measured input
    RelayAmp : LREAL;      // relay half-amplitude (out units) > 0
    MeanOut : LREAL;       // relay centre (e.g. 30 for gentle heat)
    Hyst : LREAL;          // hysteresis (deg) > sensor noise
    OutMin : LREAL; // output lower clamp
    OutMax : LREAL; // output upper clamp
    TuneRule : DINT;       // 0..3 (see header)
    MinCyc : DINT;         // periods to collect (0 -> 3, max 6)
    CycleTime : LREAL; // scan period in seconds — all block timing derives from it
    Abort : BOOL; // TRUE aborts the relay test and restores MeanOut
    Reset : BOOL; // TRUE clears the internal state and restarts bumplessly
END_VAR
VAR_OUTPUT
    Done : BOOL; // TRUE when the tuning finished — Kp/Tn/Tv outputs are valid
    Busy : BOOL; // TRUE while the relay test is oscillating
    Out : LREAL; // relay test output — switches between MeanOut +/- amplitude
    Ku : LREAL; // ultimate gain estimated from the oscillation
    Tu : LREAL;            // s
    Amp : LREAL;           // measured oscillation amplitude
    Kp : LREAL; // suggested proportional gain (Ziegler-Nichols)
    Tn : LREAL; // suggested integral time in seconds
    Tv : LREAL; // suggested derivative time in seconds
    Cycles : DINT; // complete oscillation cycles measured so far
    Err : BOOL; // error flag — invalid parameters or state
END_VAR
VAR
    hi : BOOL;
    prevHi : BOOL;
    tUp : LREAL;           // time of last upward crossing
    per1 : LREAL;          // last two periods
    per2 : LREAL;
    loPk : LREAL;
    hiPk : LREAL;
    a1 : LREAL;            // last two amplitudes
    a2 : LREAL;
    prevUp : BOOL;         // prev scan: PV >= SP
    t : LREAL;
    kuv : LREAL;
    u : LREAL;
    nc : DINT;
    rule : DINT;
END_VAR
    IF Reset THEN
        hi := FALSE;
        prevHi := FALSE;
        tUp := 0.0;
        per1 := 0.0;
        per2 := 0.0;
        loPk := 0.0;
        hiPk := 0.0;
        a1 := 0.0;
        a2 := 0.0;
        prevUp := FALSE;
        t := 0.0;
        Cycles := 0;
        Busy := FALSE;
        Done := FALSE;
        Err := FALSE;
        Out := MeanOut;
    END_IF;
    IF Execute AND NOT Done THEN
        Err := FALSE;
        IF CycleTime <= 0.0 OR RelayAmp <= 0.0 OR Hyst < 0.0 THEN
            Err := TRUE;
        ELSIF Abort THEN
            Busy := FALSE;
            Out := MeanOut;
        ELSE
            Busy := TRUE;
            t := t + CycleTime;
            // relay with hysteresis about SP
            IF hi AND Actual > Setpoint + Hyst THEN
                hi := FALSE;
            END_IF;
            IF NOT hi AND Actual < Setpoint - Hyst THEN
                hi := TRUE;
            END_IF;
            // extrema tracking between switchings
            IF hi <> prevHi THEN
                IF NOT hi THEN
                    // just switched low->... record high peak
                    IF hiPk > 0.0 THEN a2 := a1; a1 := (hiPk - loPk) * 0.5; END_IF;
                    loPk := Actual;
                    hiPk := Actual;
                ELSE
                    IF hiPk > 0.0 THEN a2 := a1; a1 := (hiPk - loPk) * 0.5; END_IF;
                    loPk := Actual;
                    hiPk := Actual;
                END_IF;
            ELSE
                IF Actual > hiPk THEN hiPk := Actual; END_IF;
                IF Actual < loPk THEN loPk := Actual; END_IF;
            END_IF;
            prevHi := hi;
            // upward crossing of SP counts a period
            IF NOT prevUp AND Actual >= Setpoint THEN
                IF tUp > 0.0 THEN
                    per2 := per1;
                    per1 := t - tUp;
                    nc := MinCyc;
                    IF nc <= 0 THEN nc := 3; END_IF;
                    IF nc > 6 THEN nc := 6; END_IF;
                    Cycles := Cycles + 1;
                    IF Cycles >= nc AND per2 > 0.0 AND a2 > 0.0 THEN
                        Tu := 0.5 * (per1 + per2);
                        Amp := 0.5 * (a1 + a2);
                        kuv := 4.0 * RelayAmp /
                              (3.14159265358979 * Amp);
                        Ku := kuv;
                        rule := TuneRule;
                        CASE rule OF
                            1: // ZN some overshoot
                                Kp := 0.33 * kuv;
                                Tn := 0.5 * Tu;
                                Tv := Tu / 3.0;
                            2: // ZN no overshoot
                                Kp := 0.2 * kuv;
                                Tn := 0.5 * Tu;
                                Tv := Tu / 3.0;
                            3: // Tyreus-Luyben
                                Kp := 0.45 * kuv;
                                Tn := 2.2 * Tu;
                                Tv := Tu / 6.3;
                        ELSE // 0: ZN classic
                                Kp := 0.6 * kuv;
                                Tn := 0.5 * Tu;
                                Tv := 0.125 * Tu;
                        END_CASE;
                        Out := MeanOut;
                        Busy := FALSE;
                        Done := TRUE;
                    END_IF;
                END_IF;
                tUp := t;
            END_IF;
            prevUp := Actual >= Setpoint;
            IF Busy THEN
                u := MeanOut;
                IF hi THEN u := u + RelayAmp; ELSE u := u - RelayAmp; END_IF;
                IF u > OutMax THEN u := OutMax; END_IF;
                IF u < OutMin THEN u := OutMin; END_IF;
                Out := u;
            END_IF;
        END_IF;
    END_IF;
END_FUNCTION_BLOCK

// FB_AtcStepIdent — open-loop step-response identification of a FOPDT
// model G(s) = K e^{-Theta s}/(1 + Tau s):
//   phase 1: Out=U0 for SettleT, baseline PV0 recorded
//   phase 2: Out=U1; PV is sampled every StoreEvery scans into a
//            512-deep trace until PV holds within TolBand for
//            SettleN samples or MaxTime is reached
//   then:    Delta = PVf - PV0; K = Delta/(U1-U0);
//            t35/t85 interpolated from the trace;
//            Tau = 0.6749*(t85 - t35); Theta = t35 - 0.4354*Tau
// Trace window = 512*StoreEvery*CycleTime — pick StoreEvery so the
// step settles inside it (e.g. Ts=0.5s, StoreEvery=20 -> 5120 s).
FUNCTION_BLOCK FB_AtcStepIdent
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    Actual : LREAL; // process value — the measured input
    U0 : LREAL;            // baseline output
    U1 : LREAL;            // step output
    SettleT : LREAL;       // baseline hold time (s) before stepping
    TolBand : LREAL;       // settle band (deg)
    SettleN : DINT;        // samples inside TolBand declaring settle (0->10)
    MaxTime : LREAL;       // give-up time (s); 0 -> window length
    StoreEvery : DINT;     // decimation (0 -> 1)
    CycleTime : LREAL; // scan period in seconds — all block timing derives from it
    Reset : BOOL; // TRUE clears the internal state and restarts bumplessly
END_VAR
VAR_OUTPUT
    Done : BOOL; // TRUE when the step identification finished — K/Tau/Theta are valid
    Busy : BOOL; // TRUE while the step response is being recorded
    Out : LREAL; // step output applied to the plant during identification
    K : LREAL; // identified process gain (delta PV / delta output)
    Tau : LREAL; // identified dominant time constant in seconds
    Theta : LREAL; // identified dead time in seconds
    Pv0 : LREAL; // process value before the step
    PvFinal : LREAL; // settled process value after the step
    T35 : LREAL; // time to 35% of the step response — identification internals
    T85 : LREAL; // time to 85% of the step response — identification internals
    Err : BOOL; // error flag — invalid parameters or state
    ErrId : INT;           // 1 params  2 trace overflow  3 tiny step
END_VAR
VAR
    tr : ARRAY[0..511] OF LREAL;
    phase : DINT;          // 1 baseline, 2 step, 3 finished
    t : LREAL;
    scnt : DINT;
    ns : DINT;             // stored samples
    sn : DINT;             // stored settle count
    i : DINT;
    dlt : LREAL;
    f35 : LREAL;
    f85 : LREAL;
    y : LREAL;
    yp : LREAL;
    tsmp : LREAL;
    se : DINT;
    nset : DINT;
END_VAR
    IF Reset THEN
        phase := 0;
        t := 0.0;
        scnt := 0;
        ns := 0;
        sn := 0;
        Busy := FALSE;
        Done := FALSE;
        Err := FALSE;
        Out := U0;
    END_IF;
    IF phase < 3 THEN
        Done := FALSE;
        Err := FALSE;
    END_IF;
    IF Execute AND phase < 3 THEN
        IF CycleTime <= 0.0 OR U1 = U0 THEN
            Err := TRUE;
            ErrId := 1;
            phase := 3;
        ELSE
            Busy := TRUE;
            se := StoreEvery;
            IF se <= 0 THEN se := 1; END_IF;
            nset := SettleN;
            IF nset <= 0 THEN nset := 10; END_IF;
            IF phase = 0 THEN
                phase := 1;
                t := 0.0;
            END_IF;
            IF phase = 1 THEN
                Out := U0;
                t := t + CycleTime;
                IF t >= SettleT THEN
                    Pv0 := Actual;
                    phase := 2;
                    t := 0.0;
                    scnt := se;        // store immediately
                    ns := 0;
                    sn := 0;
                    Out := U1;
                END_IF;
            ELSIF phase = 2 THEN
                Out := U1;
                t := t + CycleTime;
                scnt := scnt + 1;
                IF scnt >= se THEN
                    scnt := 0;
                    IF ns < 512 THEN
                        tr[ns] := Actual;
                        ns := ns + 1;
                        // settle: |pv - latest| < TolBand persisting
                        IF ns > 1 THEN
                            IF Actual - tr[ns - 2] > TolBand OR
                               tr[ns - 2] - Actual > TolBand THEN
                                sn := 0;
                            ELSE
                                sn := sn + 1;
                            END_IF;
                        END_IF;
                    ELSE
                        Err := TRUE;
                        ErrId := 2;
                    END_IF;
                END_IF;
                IF t >= MaxTime AND MaxTime > 0.0 THEN sn := nset; END_IF;
                IF ns >= 512 THEN sn := nset; END_IF;
                IF sn >= nset AND ns >= 4 THEN
                    // post-process the stored trace
                    PvFinal := tr[ns - 1];
                    dlt := PvFinal - Pv0;
                    IF dlt = 0.0 THEN
                        Err := TRUE;
                        ErrId := 3;
                    ELSE
                        tsmp := CycleTime * DINT_TO_LREAL(se);
                        f35 := -1.0;
                        f85 := -1.0;
                        yp := 0.0;
                        FOR i := 1 TO ns - 1 DO
                            y := (tr[i] - Pv0) / dlt;
                            yp := (tr[i - 1] - Pv0) / dlt;
                            IF f35 < 0.0 AND y >= 0.353 AND y > yp THEN
                                f35 := DINT_TO_LREAL(i - 1) +
                                       (0.353 - yp) / (y - yp);
                            END_IF;
                            IF f85 < 0.0 AND y >= 0.853 AND y > yp THEN
                                f85 := DINT_TO_LREAL(i - 1) +
                                       (0.853 - yp) / (y - yp);
                            END_IF;
                        END_FOR;
                        T35 := f35 * tsmp;
                        T85 := f85 * tsmp;
                        K := dlt / (U1 - U0);
                        IF f35 < 0.0 OR f85 < 0.0 THEN
                            // response never reached the marks:
                            // fall back to Tau = time to 63%, Theta = 0
                            f85 := -1.0;
                            FOR i := 1 TO ns - 1 DO
                                y := (tr[i] - Pv0) / dlt;
                                yp := (tr[i - 1] - Pv0) / dlt;
                                IF f85 < 0.0 AND y >= 0.632 AND y > yp THEN
                                    f85 := DINT_TO_LREAL(i - 1) +
                                           (0.632 - yp) / (y - yp);
                                END_IF;
                            END_FOR;
                            IF f85 >= 0.0 THEN
                                Tau := f85 * tsmp;
                            ELSE
                                Tau := DINT_TO_LREAL(ns) * tsmp;
                            END_IF;
                            Theta := 0.0;
                        ELSE
                            Tau := 0.6749 * (T85 - T35);
                            Theta := T35 - 0.4354 * Tau;
                            IF Theta < 0.0 THEN Theta := 0.0; END_IF;
                        END_IF;
                    END_IF;
                    phase := 3;
                    Busy := FALSE;
                    Done := NOT Err;
                END_IF;
            END_IF;
        END_IF;
    END_IF;
END_FUNCTION_BLOCK

// FB_AtcTuneRules — PID parameters from a FOPDT model (K, Tau, Theta
// as produced by FB_AtcStepIdent). Rule on rising Execute edge:
//   0 IMC/Rivera   lambda = max(0.25*Theta, 0.2*Tau) or Lambda input
//   1 SIMC         lambda = Theta (Skogestad; Tn = min(Tau,4*(l+th)))
//   2 ZN open-loop Kp=1.2*tau/(K*th) Tn=2th Tv=0.5th
//   3 Cohen-Coon   classic CC reaction-curve formulas
//   4 AMIGO        approx-AMIGO PI/PID (Astrom-Hagglund)
// Lambda input overrides the default for rules 0/1 when > 0.
FUNCTION_BLOCK FB_AtcTuneRules
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    K : LREAL; // process gain from step identification
    Tau : LREAL; // process time constant in seconds from step identification
    Theta : LREAL; // process dead time in seconds from step identification
    Rule : DINT; // tuning rule: 0/1 lambda, 2 Ziegler-Nichols, 3 Cohen-Coon, 4 AMIGO
    Lambda : LREAL;        // >0 overrides the rule's default lambda
END_VAR
VAR_OUTPUT
    Done : BOOL; // TRUE when the tuning-rule computation completed — Kp/Tn/Tv valid
    Err : BOOL; // error flag — invalid parameters or state
    Kp : LREAL; // computed proportional gain
    Tn : LREAL; // computed integral time in seconds
    Tv : LREAL; // computed derivative time in seconds
END_VAR
VAR
    last : BOOL;
    l : LREAL;
    r : LREAL;
END_VAR
    IF Execute AND NOT last THEN
        Done := FALSE;
        Err := FALSE;
        IF K = 0.0 OR Tau <= 0.0 OR Theta < 0.0 THEN
            Err := TRUE;
        ELSE
            l := Lambda;
            CASE Rule OF
                1: // SIMC
                    IF l <= 0.0 THEN l := Theta; END_IF;
                    IF l < 0.01 * Tau THEN l := 0.01 * Tau; END_IF;
                    Kp := Tau / (K * (l + Theta));
                    r := 4.0 * (l + Theta);
                    Tn := Tau;
                    IF r < Tn THEN Tn := r; END_IF;
                    Tv := 0.0;
                2: // Ziegler-Nichols reaction curve
                    Kp := 1.2 * Tau / (K * Theta);
                    Tn := 2.0 * Theta;
                    Tv := 0.5 * Theta;
                3: // Cohen-Coon
                    r := Theta / Tau;
                    Kp := (Tau / (K * Theta)) *
                          (1.3333 + 0.3333 * r);
                    Tn := Theta * (3.3333 + 3.3333 * r) /
                          (1.0 + 2.2 * r);
                    Tv := Theta * 0.3704 /
                          (1.0 + 0.2 * r);
                4: // AMIGO
                    r := Theta / Tau;
                    Kp := (0.2 + 0.45 / r) / K;
                    Tn := Theta * (0.4 + 0.8 / r) / (0.1 + 1.0 / r) *
                          (r + 0.1) / r;
                    Tv := 0.5 * Theta /
                          (0.3 + 1.0 / r);
            ELSE // 0: IMC/Rivera
                    IF l <= 0.0 THEN
                        l := 0.25 * Theta;
                        IF 0.2 * Tau > l THEN l := 0.2 * Tau; END_IF;
                    END_IF;
                    Kp := (Tau + 0.5 * Theta) /
                          (K * (l + 0.5 * Theta));
                    Tn := Tau + 0.5 * Theta;
                    Tv := Tau * Theta / (2.0 * Tau + Theta);
            END_CASE;
            Done := TRUE;
        END_IF;
    END_IF;
    last := Execute;
END_FUNCTION_BLOCK

// ============================ profile ============================

// ST_AtcSeg — one profile segment for FB_AtcProfile.
//   KIND  0 END      finish (Done)
//         1 DWELL    hold TGT for P1 seconds; if P2>0 the timer only
//                    advances while |PV - TGT| <= P2 (guaranteed soak)
//         2 RAMP     ramp SP to TGT at |P1| deg/s (P1<=0 acts as STEP)
//         3 RAMPT    ramp SP to TGT in exactly P1 seconds
//         4 STEP     SP := TGT immediately, advance next scan
//         5 LOOP     jump to segment TRUNC(TGT), P1 times total
//   TGT   target deg (LOOP: target segment index as LREAL)
//   P1    dwell s / ramp deg-per-s / ramp s / loop count
//   P2    guaranteed-soak band (deg); 0 = off (DWELL only)
//   EV    event word exposed on EV while the segment is active
TYPE ST_AtcSeg : STRUCT
    KIND : DINT;
    TGT : LREAL;
    P1 : LREAL;
    P2 : LREAL;
    EV : DWORD;
END_STRUCT
END_TYPE

// FB_AtcProfile — setpoint profile programmer for temperature
// recipes. Segments live in the SEG array input (write member-wise:
// prof.SEG[1].KIND := 2; ...). NUM_SEG entries are considered.
//   RUN rising edge starts (SegIdx=1; SP := PV when PvStart else SP
//   keeps its value). HOLD pauses ramp progress and dwell timers.
//   RESET aborts: Busy off, SP := PV (safe restart — no thermal jump).
// Outputs expose current SP, segment index/time, instantaneous ramp
// rate, remaining-time estimate (-1 when unbounded), the active
// segment's EV word, and Done/Busy.
FUNCTION_BLOCK FB_AtcProfile
VAR_INPUT
    SEG : ARRAY[1..32] OF ST_AtcSeg; // segment table — write SEG[i] members before RUN (ramp/soak/event bits)
    NUM_SEG : DINT;        // segments considered (1..32)
    RUN : BOOL; // TRUE advances the profile; FALSE pauses in place
    HOLD : BOOL; // TRUE freezes the segment timer while staying in the segment
    RESET : BOOL; // TRUE restarts the profile at segment 1
    PvStart : BOOL;        // start ramps from measured PV
    PV : LREAL;            // process value (PV-start, guaranteed soak)
    CycleTime : LREAL; // scan period in seconds — all block timing derives from it
END_VAR
VAR_OUTPUT
    SP : LREAL; // current interpolated setpoint output
    Done : BOOL; // TRUE when the profile ran to completion
    Busy : BOOL; // TRUE while the profile is running
    SegIdx : DINT; // index of the active segment
    SegTime : LREAL;       // s inside the active segment
    SegTgt : LREAL;        // target of the active segment
    RateNow : LREAL;       // active ramp rate (deg/s)
    RemTime : LREAL;       // est. s remaining in segment (-1 n/a)
    EV : DWORD; // event bit-word of the active segment — drive auxiliary logic
    Err : BOOL; // error flag — invalid parameters or state
END_VAR
VAR
    lc : ARRAY[1..32] OF DINT;   // remaining LOOP counts
    runLast : BOOL;
    segStart : LREAL;            // SP at segment entry
    adv : BOOL;
    i : DINT;
    n : DINT;
    k : DINT;
    r : LREAL;
    dd : LREAL;
END_VAR
    IF RESET THEN
        Busy := FALSE;
        Done := FALSE;
        SegIdx := 0;
        SegTime := 0.0;
        RateNow := 0.0;
        RemTime := -1.0;
        EV := 0;
        SP := PV;
        runLast := FALSE;
        Err := FALSE;
        RETURN;
    END_IF;
    IF RUN AND NOT runLast THEN
        IF NUM_SEG < 1 THEN
            // no segment table yet (e.g. config loads later in the
            // scan): hold the request and retry — do NOT start a
            // zero-segment profile, which would end immediately
            Err := TRUE;
        ELSE
            n := NUM_SEG;
            IF n > 32 THEN n := 32; END_IF;
            FOR i := 1 TO 32 DO
                lc[i] := TRUNC(SEG[i].P1);
            END_FOR;
            SegIdx := 1;
            SegTime := 0.0;
            IF PvStart THEN SP := PV; END_IF;
            segStart := SP;
            Busy := TRUE;
            Done := FALSE;
            Err := FALSE;
            RateNow := 0.0;
            RemTime := -1.0;
            runLast := TRUE;
        END_IF;
    END_IF;
    IF NOT RUN THEN
        runLast := FALSE;
    END_IF;
    IF Busy THEN
        IF CycleTime <= 0.0 THEN
            Err := TRUE;
            Busy := FALSE;
        ELSE
            n := NUM_SEG;
            IF n < 1 THEN n := 1; END_IF;
            IF n > 32 THEN n := 32; END_IF;
            IF SegIdx < 1 THEN SegIdx := 1; END_IF;
            IF SegIdx > n THEN
                // ran off the end without an END segment
                Busy := FALSE;
                Done := TRUE;
                EV := 0;
            ELSE
                EV := SEG[SegIdx].EV;
                adv := FALSE;
                IF NOT HOLD THEN
                    SegTime := SegTime + CycleTime;
                END_IF;
                k := TRUNC(SEG[SegIdx].KIND);
                CASE k OF
                    1: // DWELL — timer runs unless HOLD/g-soak band
                        SegTgt := SEG[SegIdx].TGT;
                        SP := SegTgt;
                        RateNow := 0.0;
                        RemTime := -1.0;
                        IF HOLD THEN
                            // frozen
                        ELSIF SEG[SegIdx].P2 > 0.0 THEN
                            // guaranteed soak: rewind the tick while
                            // PV is outside the band
                            IF PV - SegTgt > SEG[SegIdx].P2 OR
                               SegTgt - PV > SEG[SegIdx].P2 THEN
                                SegTime := SegTime - CycleTime;
                            END_IF;
                            RemTime := SEG[SegIdx].P1 - SegTime;
                        ELSE
                            RemTime := SEG[SegIdx].P1 - SegTime;
                        END_IF;
                        IF NOT HOLD AND SegTime >= SEG[SegIdx].P1 THEN
                            adv := TRUE;
                        END_IF;
                    2: // RAMP — slew at |P1| deg/s toward TGT
                        SegTgt := SEG[SegIdx].TGT;
                        r := SEG[SegIdx].P1;
                        IF r < 0.0 THEN r := -r; END_IF;
                        IF r <= 0.0 OR HOLD THEN
                            RateNow := 0.0;
                            IF r <= 0.0 THEN
                                SP := SegTgt;
                                adv := TRUE;
                            END_IF;
                        ELSE
                            dd := SegTgt - SP;
                            RateNow := r;
                            IF dd < 0.0 THEN RateNow := -r; END_IF;
                            SP := SP + RateNow * CycleTime;
                            // landing check (no overshoot)
                            IF (RateNow > 0.0 AND SP >= SegTgt) OR
                               (RateNow < 0.0 AND SP <= SegTgt) THEN
                                SP := SegTgt;
                                adv := TRUE;
                            END_IF;
                            IF RateNow <> 0.0 THEN
                                RemTime := (SegTgt - SP) / RateNow;
                            ELSE
                                RemTime := 0.0;
                            END_IF;
                        END_IF;
                    3: // RAMPT — reach TGT in P1 s from segStart
                        SegTgt := SEG[SegIdx].TGT;
                        IF SEG[SegIdx].P1 <= 0.0 THEN
                            SP := SegTgt;
                            RateNow := 0.0;
                            adv := TRUE;
                        ELSE
                            r := (SegTgt - segStart) / SEG[SegIdx].P1;
                            RateNow := r;
                            IF NOT HOLD THEN
                                SP := SP + r * CycleTime;
                                IF (r > 0.0 AND SP >= SegTgt) OR
                                   (r < 0.0 AND SP <= SegTgt) OR
                                   SegTime >= SEG[SegIdx].P1 THEN
                                    SP := SegTgt;
                                    adv := TRUE;
                                END_IF;
                            END_IF;
                            RemTime := SEG[SegIdx].P1 - SegTime;
                        END_IF;
                    4: // STEP — jump, advance next scan
                        SP := SEG[SegIdx].TGT;
                        SegTgt := SEG[SegIdx].TGT;
                        RateNow := 0.0;
                        RemTime := 0.0;
                        adv := TRUE;
                    5: // LOOP — jump back P1 times
                        SegTgt := 0.0;
                        RateNow := 0.0;
                        RemTime := -1.0;
                        IF lc[SegIdx] > 0 THEN
                            lc[SegIdx] := lc[SegIdx] - 1;
                            k := TRUNC(SEG[SegIdx].TGT);
                            IF k >= 1 AND k <= n THEN
                                SegIdx := k;
                                SegTime := 0.0;
                                segStart := SP;
                            ELSE
                                adv := TRUE;   // bad target: drop
                            END_IF;
                        ELSE
                            adv := TRUE;
                        END_IF;
                ELSE // 0 END (and unknown kinds terminate)
                        RateNow := 0.0;
                        RemTime := -1.0;
                        Busy := FALSE;
                        Done := TRUE;
                        EV := 0;
                END_CASE;
                IF adv AND Busy THEN
                    SegIdx := SegIdx + 1;
                    SegTime := 0.0;
                    segStart := SP;
                    RateNow := 0.0;
                    EV := 0;
                END_IF;
            END_IF;
        END_IF;
    END_IF;
END_FUNCTION_BLOCK

// ------------------------------------------------------------------
// Fieldbus analog scaling — raw int16 channel counts <-> engineering
// units. EL3104/EL3114 analog inputs deliver signed 16-bit counts
// (-32768..32767 for ±10 V / 0..20 mA ranges); EL4104/EL4114 outputs
// take the same counts back. Scale these in logic — terminal range
// selection itself is master/SDO configuration, not program data.
//
// FB_AtcAiScale:  EU = Raw * Scale + Offset   (in, optional PT1 filter)
// FB_AtcAoScale:  counts = (EU - Offset) / Scale, clamped to int16
// ------------------------------------------------------------------

// FB_AtcAiScale — analog input lineariser. Raw is the signed channel
// count (DINT so INT16 sign-extends cleanly); Out is engineering
// units. FiltT > 0 applies a PT1 low-pass to the raw counts before
// scaling (transmitter noise); 0 = passthrough.
FUNCTION_BLOCK FB_AtcAiScale
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    Raw : DINT;           // channel counts, e.g. EL3104 AI pin (INT)
    Scale : LREAL;        // EU per count
    Offset : LREAL;       // EU at Raw = 0
    FiltT : LREAL;        // PT1 filter time constant (s); <=0 = off
    CycleTime : LREAL; // scan period in seconds — all block timing derives from it
    Reset : BOOL; // TRUE clears the internal state and restarts bumplessly
END_VAR
VAR_OUTPUT
    Done : BOOL; // TRUE while the block ran this scan
    Out : LREAL;          // engineering units
    RawF : LREAL;         // filtered counts (diagnostic)
END_VAR
VAR
    xf : LREAL;
    rflt : LREAL;
    have : BOOL;
END_VAR
    Done := FALSE;
    IF Reset THEN
        xf := 0.0;
        rflt := 0.0;
        have := FALSE;
    END_IF;
    IF Execute AND CycleTime > 0.0 THEN
        IF FiltT > 0.0 THEN
            IF NOT have THEN
                rflt := DINT_TO_LREAL(Raw);
                have := TRUE;
            ELSE
                rflt := rflt + (DINT_TO_LREAL(Raw) - rflt) *
                        (CycleTime / (FiltT + CycleTime));
            END_IF;
        ELSE
            rflt := DINT_TO_LREAL(Raw);
        END_IF;
        xf := rflt;
        Out := xf * Scale + Offset;
        RawF := xf;
        Done := TRUE;
    END_IF;
END_FUNCTION_BLOCK

// FB_AtcAoScale — analog output scaler: engineering units -> int16
// channel counts for EL4104/EL4114 AO pins. Result is clamped to the
// signed 16-bit range; OutBad flags saturation.
FUNCTION_BLOCK FB_AtcAoScale
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    In : LREAL;           // engineering units
    Scale : LREAL;        // EU per count
    Offset : LREAL;       // EU at counts = 0
    CycleTime : LREAL; // scan period in seconds — all block timing derives from it
    Reset : BOOL; // TRUE clears the internal state and restarts bumplessly
END_VAR
VAR_OUTPUT
    Done : BOOL; // TRUE while the block ran this scan
    Counts : INT;         // channel counts for the AO pin (int16)
    OutBad : BOOL;        // saturated at int16 rail
END_VAR
VAR
    v : LREAL;
END_VAR
    Done := FALSE;
    OutBad := FALSE;
    IF Reset THEN
        Counts := 0;
    END_IF;
    IF Execute AND CycleTime > 0.0 AND Scale <> 0.0 THEN
        v := (In - Offset) / Scale;
        IF v > 32767.0 THEN
            v := 32767.0;
            OutBad := TRUE;
        ELSIF v < -32768.0 THEN
            v := -32768.0;
            OutBad := TRUE;
        END_IF;
        Counts := LREAL_TO_INT(v);
        Done := TRUE;
    END_IF;
END_FUNCTION_BLOCK
// ---- FB_AtcLethality: F0 accumulation + divert (US-007) ---------------
// F0 = INT 10^((T - Tref)/Z) dt while product is in the hold zone.
// SensorOK=FALSE freezes accumulation AND asserts Divert (product
// must not pass on unproven lethality). Exit pulses Divert when the
// accumulated F0 is still below F0Target at the exit sensor.
FUNCTION_BLOCK FB_AtcLethality
VAR_INPUT
    Temp : LREAL; // product temperature input driving the F0 accumulation
    InProduct : BOOL;    // product inside hold zone
    SensorOK : BOOL; // temperature-sensor validity — FALSE freezes accumulation and diverts
    ExitProduct : BOOL;  // product at exit sensor (level)
    Tref : LREAL;        // reference temp, degC (e.g. 70 HTST, 121 retort)
    Z : LREAL;           // z-value, degC (typically 7..10)
    F0Target : LREAL;    // required minutes
    CycleTime : LREAL;   // s per scan
    Reset : BOOL; // TRUE zeroes the accumulated lethality
END_VAR
VAR_OUTPUT
    F0 : LREAL;          // accumulated lethality, minutes
    Rate : LREAL;        // current lethality rt (F0/min)
    Frozen : BOOL;       // accumulation frozen by sensor fault
    Divert : BOOL;       // exit product under-lethality -> rework
    Done : BOOL;         // F0 target reached while InProduct
END_VAR
VAR
    acc : LREAL;
    frz : BOOL;
    rt : LREAL;
    zsafe : LREAL;
    trf : LREAL;
END_VAR
    zsafe := Z;
    IF zsafe <= 0.0 THEN zsafe := 10.0; END_IF;
    trf := Tref;
    IF Reset THEN acc := 0.0; frz := FALSE; END_IF;
    IF NOT SensorOK THEN frz := TRUE; END_IF;
    Frozen := frz;
    // lethal rt: 10^((T-Tref)/Z) is the fraction of reference
    // lethality per unit time; F0 in minutes needs /60 scaling.
    IF InProduct AND SensorOK AND NOT frz THEN
        rt := F_AtcPow(10.0, (Temp - trf) / zsafe) / 60.0;
        acc := acc + rt * CycleTime;
        IF acc < 0.0 THEN acc := 0.0; END_IF;
    ELSE
        rt := 0.0;
    END_IF;
    Rate := rt;
    F0 := acc;
    Done := InProduct AND acc >= F0Target;
    Divert := ExitProduct AND (acc < F0Target OR frz);
END_FUNCTION_BLOCK


// FB_AtcHeaterChannel — one heater channel end-to-end: auto/manual
// select -> clamp -> interlock -> FB_AtcPwm -> DO. Composes the
// guided path for controller -> PWM -> field DO so each channel is
// a single block in FBD/ST. InterlockBad reports Execute with the
// permissive chain open; DO is forced FALSE while inhibited (the
// PWM phase is held, not reset, so a brief inhibit does not
// restart the period).
FUNCTION_BLOCK FB_AtcHeaterChannel
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    Enable : BOOL; // channel enable — FALSE forces the output off
    Auto : BOOL;             // FALSE -> ManualMV path
    MV : LREAL;              // auto controller output 0..100 %
    ManualMV : LREAL;        // manual output 0..100 %
    InterlockOK : BOOL; // permissive chain input — FALSE forces the output off
    Period : LREAL;          // PWM period (s) > 0; 1.0 = 1 Hz
    MinOn : LREAL;           // min on-time (s)
    CycleTime : LREAL; // scan period in seconds — all block timing derives from it
END_VAR
VAR_OUTPUT
    Done : BOOL; // TRUE while the block ran this scan
    Q : BOOL;                // PWM output to the field DO
    DutyApplied : LREAL;     // clamped duty actually commanded
    InterlockBad : BOOL;     // Execute AND NOT (Enable AND InterlockOK)
    Active : BOOL;           // Execute AND permissives AND duty > 0
END_VAR
VAR
    pwm : FB_AtcPwm;
    sel : LREAL;
    ok : BOOL;
END_VAR
    Done := FALSE;
    sel := MV;
    IF NOT Auto THEN sel := ManualMV; END_IF;
    IF sel < 0.0 THEN sel := 0.0; END_IF;
    IF sel > 100.0 THEN sel := 100.0; END_IF;
    DutyApplied := sel;
    ok := Enable AND InterlockOK;
    InterlockBad := Execute AND NOT ok;
    Active := Execute AND ok AND sel > 0.0;
    IF Execute AND ok AND CycleTime > 0.0 AND Period > 0.0 THEN
        pwm.Execute := TRUE;
        pwm.Duty := sel;
        pwm.Period := Period;
        pwm.MinOn := MinOn;
        pwm.CycleTime := CycleTime;
        pwm.Reset := FALSE;
        pwm();
        Q := pwm.Q;
        Done := TRUE;
    ELSE
        Q := FALSE;
        IF Execute THEN Done := TRUE; END_IF;
    END_IF;
END_FUNCTION_BLOCK

// ======================== plant simulator ==========================
// FB_AtcPlant — reusable thermal plant model for closed-loop testing
// of controllers and autotuners inside the PLC/simulator (the test
// cases otherwise inline ad-hoc lag updates).  FOPDT by default;
// Tau2 > 0 cascades a second lag (SOPDT).  Theta implements a pure
// transport delay through a 1024-sample ring buffer.
//
//   U (0..100 %) -> [dead time Theta] -> K gain -> lag Tau1
//                -> [lag Tau2] -> PV ; DistU adds a load disturbance
//                at the plant input, AmbC adds ambient drift toward
//                Tamb at rate 1/TauAmb.
//
// Discrete update (same exponential-Euler form the suite uses):
//   x += (target - x) * CycleTime / (Tau + CycleTime)
// NoiseAmp > 0 adds deterministic dither (LCG, reproducible runs).
FUNCTION_BLOCK FB_AtcPlant
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    U : LREAL;             // manipulated input (e.g. 0..100 %)
    K : LREAL;             // process gain (PV units per U unit)
    Tau1 : LREAL;          // primary time constant (s) > 0
    Tau2 : LREAL;          // second lag (s); 0 = FOPDT
    Theta : LREAL;         // dead time (s); 0 = none
    Pv0 : LREAL;           // initial PV (also RESET value)
    DistU : LREAL;         // constant load disturbance (U units)
    Taamb : LREAL;         // ambient temperature
    TauAmb : LREAL;        // ambient coupling time constant (s); 0 = off
    NoiseAmp : LREAL;      // deterministic dither amplitude; 0 = off
    CycleTime : LREAL; // scan period in seconds — all block timing derives from it
    Reset : BOOL; // TRUE clears the internal state and restarts bumplessly
END_VAR
VAR_OUTPUT
    PV : LREAL; // simulated process value — wire it to the controller Actual
    Done : BOOL; // TRUE while the block ran this scan
    Err : BOOL; // error flag — invalid parameters or state
END_VAR
VAR
    buf : ARRAY[0..1023] OF LREAL;
    head : DINT;
    ndly : DINT;
    x1 : LREAL;
    x2 : LREAL;
    uin : LREAL;
    n : DINT;
    lcg : UDINT;
    i : DINT;
    target : LREAL;
    dt : LREAL;
    amb : LREAL;
END_VAR
    IF Reset THEN
        PV := Pv0;
        x1 := Pv0;
        x2 := Pv0;
        uin := Pv0;
        head := 0;
        lcg := 12345;
        Done := FALSE;
        Err := FALSE;
        FOR i := 0 TO 1023 DO buf[i] := Pv0; END_FOR;
        RETURN;
    END_IF;
    IF CycleTime <= 0.0 OR Tau1 <= 0.0 OR K = 0.0 THEN
        Err := TRUE;
        Done := FALSE;
        RETURN;
    END_IF;
    Err := FALSE;
    Done := TRUE;
    dt := CycleTime;
    ndly := 0;
    IF Theta > 0.0 THEN
        ndly := TRUNC(Theta / dt);
        IF ndly > 1023 THEN ndly := 1023; END_IF;
    END_IF;
    /* push current effective input into the delay line */
    uin := K * U + DistU;
    buf[head] := uin;
    head := (head + 1) MOD 1024;
    /* delayed sample: ndly samples back from the newest write */
    i := head - 1 - ndly;
    IF i < 0 THEN i := i + 1024; END_IF;
    IF i < 0 THEN i := 0; END_IF;
    target := buf[i];
    /* lag 1 */
    dt := dt / (Tau1 + dt);
    x1 := x1 + (target - x1) * dt;
    IF Tau2 > 0.0 THEN
        dt := CycleTime / (Tau2 + CycleTime);
        x2 := x2 + (x1 - x2) * dt;
    ELSE
        x2 := x1;
    END_IF;
    /* ambient drift: pull toward Taamb */
    IF TauAmb > 0.0 AND Taamb <> 0.0 THEN
        amb := Taamb + (x2 - Taamb) *
               (1.0 - CycleTime / (TauAmb + CycleTime));
        x2 := amb;
    END_IF;
    /* deterministic dither (Numerical Recipes LCG) */
    IF NoiseAmp > 0.0 THEN
        lcg := lcg * 1664525 + 1013904223;
        n := UDINT_TO_DINT(lcg MOD 2001) - 1000;
        x2 := x2 + NoiseAmp * DINT_TO_LREAL(n) / 1000.0;
    END_IF;
    PV := x2;
END_FUNCTION_BLOCK

// ========================= trend recorder ==========================
// FB_AtcTrend — circular-sample trend buffer for batch capture
// (autotune curves, profile history, spike forensics).  Records
// Value every CycleTime into a ring of DEPTH samples (<=512); the
// ring always keeps the most recent DEPTH samples, so pre-trigger
// history is free.  On Trig rising edge (when armed) the write index
// is latched into TrigIdx; recording continues for Post samples then
// Done pulses — the window Buf[TrigIdx .. TrigIdx+Post) (mod DEPTH)
// is the triggered capture.
//
// Readback: Buf[i] is the sample written i positions ago relative to
// Wr-1 (i.e. chronological oldest->newest is Wr, Wr+1, ... mod DEPTH).
// TBuf carries the same layout in seconds since Reset.
FUNCTION_BLOCK FB_AtcTrend
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    CycleTime : LREAL; // scan period in seconds — all block timing derives from it
    Value : LREAL; // sampled value — one sample per StoreEvery scans
    Depth : DINT;          // ring capacity request (1..512)
    PostN : DINT;          // post-trigger samples before Done (>=0)
    Arm : BOOL;            // re-arm trigger (level)
    Trig : BOOL;           // trigger input
    Reset : BOOL; // TRUE clears the internal state and restarts bumplessly
END_VAR
VAR_OUTPUT
    Busy : BOOL; // TRUE while the trace is recording
    Done : BOOL; // TRUE while the block ran this scan
    Full : BOOL;           // ring wrapped at least once
    Count : UDINT;         // total samples recorded
    Wr : DINT;             // next write index (0..DEPTH-1)
    TrigIdx : DINT;        // ring index of last trigger (-1 none)
    Left : DINT;           // post-trigger samples remaining
    Buf : ARRAY[0..511] OF LREAL; // ring of recorded samples — oldest at Wr index
    TBuf : ARRAY[0..511] OF LREAL; // timestamps of the samples in seconds since Reset
END_VAR
VAR
    dep : DINT;
    post : DINT;
    pos : DINT;
    cnt : UDINT;
    t : LREAL;
    trigSeen : BOOL;
    armed : BOOL;
    i : DINT;
    edge : BOOL;
END_VAR
    IF Reset THEN
        pos := 0;
        cnt := 0;
        t := 0.0;
        TrigIdx := -1;
        Left := 0;
        Busy := FALSE;
        Done := FALSE;
        Full := FALSE;
        trigSeen := FALSE;
        armed := Arm;
        FOR i := 0 TO 511 DO
            Buf[i] := 0.0;
            TBuf[i] := 0.0;
        END_FOR;
        RETURN;
    END_IF;
    dep := Depth;
    IF dep < 1 THEN dep := 1; END_IF;
    IF dep > 512 THEN dep := 512; END_IF;
    IF PostN < 0 THEN post := 0; ELSE post := PostN; END_IF;
    /* trigger edge (only while armed) */
    edge := Trig AND NOT trigSeen;
    trigSeen := Trig;
    IF edge AND armed AND TrigIdx < 0 THEN
        TrigIdx := pos;
        Left := post;
        Busy := TRUE;
        Done := FALSE;
        armed := FALSE;
    END_IF;
    IF Execute AND CycleTime > 0.0 THEN
        Buf[pos] := Value;
        TBuf[pos] := t;
        pos := (pos + 1) MOD dep;
        cnt := cnt + 1;
        t := t + CycleTime;
        IF pos = 0 AND cnt > 0 THEN Full := TRUE; END_IF;
        IF Busy AND Left > 0 THEN
            Left := Left - 1;
            IF Left = 0 THEN
                Busy := FALSE;
                Done := TRUE;
            END_IF;
        END_IF;
    END_IF;
    Wr := pos;
    Count := cnt;
    /* outputs for FBD/IDE visibility */
    TrigIdx := TrigIdx;
END_FUNCTION_BLOCK

// ======================== gain scheduling ==========================
// FB_AtcGainSchedule — piecewise-linear gain schedule: maps a
// scheduling variable X (typically PV or a recipe index) to PID
// gains through an N-point breakpoint table.  Output feeds
// FB_AtcPid.Kp/Tn/Tv directly.  X clamps to the end segments;
// equal-X breakpoints divide by zero -> Err.
//
//   TableX[i], TableKp[i], TableTn[i], TableTv[i] for i = 1..N
//   (N = 2..8, strictly increasing X).
FUNCTION_BLOCK FB_AtcGainSchedule
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    X : LREAL;             // scheduling variable
    NPts : DINT;           // active breakpoints (2..8)
    TableX : ARRAY[1..8] OF LREAL; // schedule abscissa — strictly increasing operating points
    TableKp : ARRAY[1..8] OF LREAL; // Kp value at each TableX point
    TableTn : ARRAY[1..8] OF LREAL; // Tn value at each TableX point
    TableTv : ARRAY[1..8] OF LREAL; // Tv value at each TableX point
END_VAR
VAR_OUTPUT
    Done : BOOL; // TRUE while the block ran this scan
    Err : BOOL; // error flag — invalid parameters or state
    Kp : LREAL; // interpolated proportional gain for the current operating point
    Tn : LREAL; // interpolated integral time
    Tv : LREAL; // interpolated derivative time
    Seg : DINT;            // segment index the X fell into (1..N-1)
    Frac : LREAL;          // 0..1 position inside the segment
END_VAR
VAR
    n : DINT;
    i : DINT;
    x0 : LREAL;
    x1 : LREAL;
    f : LREAL;
    bad : BOOL;
END_VAR
    Done := FALSE;
    Err := FALSE;
    IF NOT Execute THEN RETURN; END_IF;
    n := NPts;
    IF n < 2 THEN n := 2; END_IF;
    IF n > 8 THEN n := 8; END_IF;
    bad := FALSE;
    FOR i := 2 TO n DO
        IF TableX[i] <= TableX[i - 1] THEN bad := TRUE; END_IF;
    END_FOR;
    IF bad THEN
        Err := TRUE;
        RETURN;
    END_IF;
    /* locate segment: X <= TableX[1] -> seg 1 frac 0;
       X >= TableX[n] -> seg n-1 frac 1 */
    Seg := 1;
    Frac := 0.0;
    IF X <= TableX[1] THEN
        Seg := 1;
        Frac := 0.0;
    ELSIF X >= TableX[n] THEN
        Seg := n - 1;
        Frac := 1.0;
    ELSE
        i := 2;
        WHILE i <= n AND X > TableX[i] DO
            i := i + 1;
        END_WHILE;
        Seg := i - 1;
        x0 := TableX[Seg];
        x1 := TableX[Seg + 1];
        f := (X - x0) / (x1 - x0);
        Frac := f;
    END_IF;
    i := Seg;
    Kp := TableKp[i] + (TableKp[i + 1] - TableKp[i]) * Frac;
    Tn := TableTn[i] + (TableTn[i + 1] - TableTn[i]) * Frac;
    Tv := TableTv[i] + (TableTv[i + 1] - TableTv[i]) * Frac;
    Done := TRUE;
END_FUNCTION_BLOCK

// ========================= auto tune ==============================
// FB_AtcAutoTune — one-shot relay autotune with bumpless PID
// handoff.  Wraps FB_AtcRelayTune: while tuning, Out carries the
// relay drive and PidTrack/PidTrackVal tell the caller to hold
// FB_AtcPid in TrackEn mode tracking the relay output.  On tuner
// Done the computed Kp/Tn/Tv are exposed for one handoff scan
// (PidTrack still TRUE), then PidTrack drops so the PID — already
// tracking the final drive — takes over without a bump.
//
//   Caller wiring:
//     at(Execute:=run, Setpoint:=sp, Actual:=pv, CycleTime:=dt, ...);
//     pid(Kp:=at.Kp, Tn:=at.Tn, Tv:=at.Tv,
//         TrackEn:=at.PidTrack, TrackVal:=at.PidTrackVal, ...);
//     ao := at.Out;   // relay during tune, PID output after Done
//
//   Phases: 0 idle -> 1 tuning -> 2 handoff (1 scan) -> 3 done.
//   Re-tune: pulse Reset, or drop Execute and raise it again.
//   Abort stops the relay test (phase->0, Done stays FALSE).
FUNCTION_BLOCK FB_AtcAutoTune
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    Setpoint : LREAL; // setpoint — the target value
    Actual : LREAL; // process value — the measured input
    CycleTime : LREAL; // scan period in seconds — all block timing derives from it
    RelayAmp : LREAL;      // relay half-amplitude (out units) > 0
    MeanOut : LREAL;       // relay centre
    Hyst : LREAL;          // hysteresis (deg)
    OutMin : LREAL; // output lower clamp
    OutMax : LREAL; // output upper clamp
    TuneRule : DINT;       // 0..3 (ZN classic/overshoot/none, TL)
    MinCyc : DINT;         // periods to collect (0 -> 3, max 6)
    Abort : BOOL; // TRUE aborts the relay test — phase back to idle
    Reset : BOOL; // TRUE clears the internal state and restarts bumplessly
    PidOut : LREAL;        // PID output, passed through after Done
END_VAR
VAR_OUTPUT
    Done : BOOL;           // tuning finished; gains valid
    Busy : BOOL;           // relay test running
    Err : BOOL; // error flag — invalid parameters or state
    Out : LREAL;           // plant drive (see header)
    Kp : LREAL; // tuned proportional gain — valid when done
    Tn : LREAL; // tuned integral time in seconds
    Tv : LREAL; // tuned derivative time in seconds
    Ku : LREAL; // ultimate gain measured during the relay test
    Tu : LREAL; // ultimate oscillation period in seconds
    Amp : LREAL; // oscillation amplitude measured around the setpoint
    Cycles : DINT; // complete relay cycles measured
    PidTrack : BOOL;       // -> FB_AtcPid.TrackEn
    PidTrackVal : LREAL;   // -> FB_AtcPid.TrackVal
END_VAR
VAR
    rt : FB_AtcRelayTune;
    phase : DINT;          // 0 idle, 1 tuning, 2 handoff, 3 done
    lastOut : LREAL;       // last actual relay drive
    wasEx : BOOL;
    aborted : BOOL;        // Abort seen; blocks auto-restart
END_VAR
    Done := FALSE;
    Err := FALSE;
    Busy := FALSE;
    IF Reset THEN
        phase := 0;
        lastOut := MeanOut;
        wasEx := FALSE;
        aborted := FALSE;
    END_IF;
    IF NOT Execute THEN
        aborted := FALSE;
    END_IF;
    IF CycleTime <= 0.0 THEN
        Err := TRUE;
    END_IF;
    // retune on Execute rising edge out of phase 3
    IF phase = 3 AND wasEx = FALSE AND Execute THEN
        phase := 1;
        lastOut := MeanOut;
        rt(Execute := FALSE, Setpoint := Setpoint,
           Actual := Actual, RelayAmp := RelayAmp,
           MeanOut := MeanOut, Hyst := Hyst,
           OutMin := OutMin, OutMax := OutMax,
           TuneRule := TuneRule, MinCyc := MinCyc,
           CycleTime := CycleTime, Abort := FALSE,
           Reset := TRUE);
    END_IF;
    wasEx := Execute;
    rt(Execute := Execute AND phase = 1, Setpoint := Setpoint,
       Actual := Actual, RelayAmp := RelayAmp, MeanOut := MeanOut,
       Hyst := Hyst, OutMin := OutMin, OutMax := OutMax,
       TuneRule := TuneRule, MinCyc := MinCyc,
       CycleTime := CycleTime, Abort := Abort,
       Reset := Reset);
    IF phase = 1 AND rt.Busy THEN
        lastOut := rt.Out;
    END_IF;
    CASE phase OF
        0:
            IF Execute AND NOT Err AND NOT aborted THEN
                phase := 1;
                lastOut := MeanOut;
                rt(Execute := Execute, Setpoint := Setpoint,
                   Actual := Actual, RelayAmp := RelayAmp,
                   MeanOut := MeanOut, Hyst := Hyst,
                   OutMin := OutMin, OutMax := OutMax,
                   TuneRule := TuneRule, MinCyc := MinCyc,
                   CycleTime := CycleTime, Abort := FALSE,
                   Reset := TRUE);
            END_IF;
            Out := lastOut;
            PidTrack := Execute AND NOT Err AND NOT aborted;
            PidTrackVal := lastOut;
        1:
            IF NOT Execute THEN
                // hold: freeze drive, keep PID tracking
                Out := lastOut;
                PidTrack := TRUE;
                PidTrackVal := lastOut;
            ELSIF Abort THEN
                phase := 0;
                aborted := TRUE;
                Out := lastOut;
                PidTrack := TRUE;
                PidTrackVal := lastOut;
            ELSIF rt.Done THEN
                // gains already on rt outputs; one handoff scan
                Kp := rt.Kp; Tn := rt.Tn; Tv := rt.Tv;
                Ku := rt.Ku; Tu := rt.Tu; Amp := rt.Amp;
                Cycles := rt.Cycles;
                Done := TRUE;
                Out := lastOut;
                PidTrack := TRUE;
                PidTrackVal := lastOut;
                phase := 2;
            ELSIF rt.Err THEN
                Err := TRUE;
                Out := lastOut;
                PidTrack := TRUE;
                PidTrackVal := lastOut;
                phase := 0;
            ELSE
                Out := rt.Out;
                PidTrack := TRUE;
                PidTrackVal := rt.Out;
            END_IF;
        2:
            // handoff scan done -> release track next scan
            Done := TRUE;
            Out := lastOut;
            PidTrack := FALSE;
            PidTrackVal := lastOut;
            phase := 3;
        ELSE // 3: done
            Done := TRUE;
            Out := PidOut;
            PidTrack := FALSE;
            PidTrackVal := lastOut;
    END_CASE;
    IF phase = 1 THEN
        Busy := TRUE;
        Kp := rt.Kp; Tn := rt.Tn; Tv := rt.Tv;
        Ku := rt.Ku; Tu := rt.Tu; Amp := rt.Amp;
        Cycles := rt.Cycles;
    END_IF;
END_FUNCTION_BLOCK

// =========================== recipe ==============================
// FB_AtcBatch — batch recipe sequencer tying the temp-control
// blocks into one object: optional relay autotune phase, then a
// FB_AtcProfile run, with FB_AtcTrend recording PV throughout.
//
//   Configure segments member-wise before START:
//     rcp.SEG[1].KIND := 2; rcp.SEG[1].TGT := 150.0; ...
//     rcp.nseg := 4;
//   (SEG/nseg are internal members — reachable like any FB state.)
//
//   Phases: 0 idle -> 1 autotune (if AutoTune) -> 2 profile -> 3
//   done.  Outputs Kp/Tn/Tv carry preset gains (AutoTune=FALSE) or
//   the autotuned values; PidTrack/PidTrackVal pass through the
//   autotune handoff so the caller wires FB_AtcPid unchanged.
//   Out carries the plant drive: relay output while tuning,
//   PidOut afterwards — wire plant.U := rcp.Out unconditionally.
//   Trend internals reachable as rcp.tr.Buf / rcp.tr.TrigIdx.
FUNCTION_BLOCK FB_AtcBatch
VAR_INPUT
    Execute : BOOL; // run enable — the block processes only while TRUE
    START : BOOL;          // level; begins on rising edge in idle
    HOLD : BOOL;           // passed to profile (pauses ramps/dwells)
    RESET : BOOL; // TRUE restarts the batch at segment 1
    PV : LREAL;            // process value
    CycleTime : LREAL; // scan period in seconds — all block timing derives from it
    AutoTune : BOOL;       // run autotune ph before profile
    SP_Tune : LREAL;       // autotune setpoint
    RelayAmp : LREAL; // relay output amplitude for the auto-tune phase
    MeanOut : LREAL; // relay center output during tuning
    Hyst : LREAL; // relay hysteresis around the setpoint
    OutMin : LREAL; // output lower clamp
    OutMax : LREAL; // output upper clamp
    TuneRule : DINT; // tuning rule applied to the identification results
    MinCyc : DINT; // minimum relay cycles before a tune is accepted
    AbortTune : BOOL; // TRUE aborts the tuning phase
    PresetKp : LREAL;      // gains used when AutoTune = FALSE
    PresetTn : LREAL; // Tn override — > 0 skips tuning and uses this integral time
    PresetTv : LREAL; // Tv override — used with PresetTn
    TrendEn : BOOL; // TRUE records the batch trend trace
    TrendDepth : DINT;     // 1..512
    PostN : DINT; // post-trigger samples recorded after the trend trigger
    TrigSeg : DINT;        // segment index that triggers trend (0=off)
    PidOut : LREAL;        // PID output passthrough
END_VAR
VAR_OUTPUT
    SP : LREAL; // current profile setpoint output
    Kp : LREAL; // active proportional gain (tuned or preset)
    Tn : LREAL; // active integral time
    Tv : LREAL; // active derivative time
    Out : LREAL;           // plant drive (see header)
    Busy : BOOL; // TRUE while the batch is running
    Done : BOOL; // TRUE when the batch profile completed
    Err : BOOL; // error flag — invalid parameters or state
    Phase : DINT;          // 0 idle 1 tune 2 profile 3 done
    SegIdx : DINT; // index of the active profile segment
    SegTime : LREAL; // seconds inside the active segment
    EV : DWORD; // event bit-word of the active segment
    RateNow : LREAL; // current process rate-of-change — exotherm diagnostics
    PidTrack : BOOL; // TRUE while the PID is held in track mode — mirror for diagnostics
    PidTrackVal : LREAL; // track value fed to the PID — mirror for diagnostics
    TrendTrigIdx : DINT; // ring index of the trend trigger point
    TrendDone : BOOL; // TRUE when the post-trigger trend recording completed
END_VAR
VAR
    prof : FB_AtcProfile;
    aut : FB_AtcAutoTune;
    tr : FB_AtcTrend;
    SEG : ARRAY[1..32] OF ST_AtcSeg;
    nseg : DINT;
    ph : DINT;
    i : DINT;
    trRst : BOOL;         // pulse: (re)arm trend on profile entry
END_VAR
    Done := FALSE;
    Err := FALSE;
    Busy := FALSE;
    IF RESET THEN
        ph := 0;
        trRst := TRUE;
        tr(Execute := FALSE, CycleTime := CycleTime, Value := PV,
           Depth := 1, PostN := 0, Arm := FALSE, Trig := FALSE,
           Reset := TRUE);
    END_IF;
    IF CycleTime <= 0.0 THEN
        Err := TRUE;
    END_IF;
    // push segment table into the profile block (array call-args do
    // not bind in the MIR, so copy member-wise every scan)
    FOR i := 1 TO 32 DO
        prof.SEG[i].KIND := SEG[i].KIND;
        prof.SEG[i].TGT := SEG[i].TGT;
        prof.SEG[i].P1 := SEG[i].P1;
        prof.SEG[i].P2 := SEG[i].P2;
        prof.SEG[i].EV := SEG[i].EV;
    END_FOR;
    aut(Execute := Execute AND ph = 1, Setpoint := SP_Tune,
        Actual := PV, CycleTime := CycleTime,
        RelayAmp := RelayAmp, MeanOut := MeanOut, Hyst := Hyst,
        OutMin := OutMin, OutMax := OutMax, TuneRule := TuneRule,
        MinCyc := MinCyc, Abort := AbortTune, Reset := FALSE,
        PidOut := PidOut);
    prof(RUN := ph = 2, HOLD := HOLD,
         RESET := FALSE, PvStart := TRUE, PV := PV,
         CycleTime := CycleTime, NUM_SEG := nseg);
    IF TrendEn AND ph = 2 THEN
        tr(Execute := TRUE, CycleTime := CycleTime, Value := PV,
           Depth := TrendDepth, PostN := PostN, Arm := TRUE,
           Trig := TrigSeg > 0 AND prof.SegIdx = TrigSeg,
           Reset := trRst);
        trRst := FALSE;
    END_IF;
    SegIdx := prof.SegIdx;
    SegTime := prof.SegTime;
    EV := prof.EV;
    RateNow := prof.RateNow;
    TrendTrigIdx := tr.TrigIdx;
    TrendDone := tr.Done;
    CASE ph OF
        0:
            Kp := PresetKp; Tn := PresetTn; Tv := PresetTv;
            PidTrack := FALSE; PidTrackVal := 0.0;
            SP := PV;
            Out := PidOut;
            IF Execute AND START AND NOT Err THEN
                IF nseg < 1 THEN
                    Err := TRUE;
                ELSIF AutoTune THEN
                    ph := 1;
                ELSE
                    ph := 2;
                    trRst := TRUE;
                END_IF;
            END_IF;
        1:
            Kp := aut.Kp; Tn := aut.Tn; Tv := aut.Tv;
            PidTrack := aut.PidTrack;
            PidTrackVal := aut.PidTrackVal;
            SP := SP_Tune;
            Out := aut.Out;
            IF aut.Err THEN
                Err := TRUE;
                ph := 0;
            ELSIF aut.Done THEN
                ph := 2;
                trRst := TRUE;
            END_IF;
            Busy := TRUE;
        2:
            // gains stay at whatever phase 1 left (autotuned) or the
            // presets — do not overwrite here
            PidTrack := FALSE; PidTrackVal := 0.0;
            SP := prof.SP;
            Out := PidOut;
            IF prof.Err THEN
                Err := TRUE;
                ph := 0;
            ELSIF prof.Done THEN
                ph := 3;
            END_IF;
            Busy := TRUE;
        ELSE // 3 done
            Done := TRUE;
            SP := prof.SP;
            Out := PidOut;
            PidTrack := FALSE; PidTrackVal := 0.0;
    END_CASE;
    Phase := ph;
END_FUNCTION_BLOCK
// ============================ sensor linearization ============================
// Analog-sensor -> temperature conversion, mirroring the Tether C++
// headers tether/control/thermal/{Thermocouple,PlatinumRtd,NickelRtd,
// NtcThermistor}.hpp (ITS-90/DIN 43760 reference functions).
//
//   ST_AtcTcType    thermocouple selector (TC_B..TC_T = 0..7)
//   ST_AtcRtdType   RTD selector (PT100/PT500/PT1000/Ni100/Ni1000 = 0..4)
//   ST_AtcNtcModel  NTC model selector (NTC_BETA=0, NTC_SH=1)
// Enum members carry positional ordinals (0-based) — the compiler
// assigns values by declaration order, so the := initializers below
// document, not override, the runtime values.
//
// Conversion functions return -1.0E+30 on out-of-range input; the FB_*
// wrappers expose that as Valid=FALSE. All are pure/stateless except
// the FBs, which add an optional PT1 filter on the raw signal.

TYPE ST_AtcTcType : (
    TC_B := 0, TC_E := 1, TC_J := 2, TC_K := 3,
    TC_N := 4, TC_R := 5, TC_S := 6, TC_T := 7
);
END_TYPE

TYPE ST_AtcRtdType : (
    RTD_PT100 := 0, RTD_PT500 := 1, RTD_PT1000 := 2,
    RTD_NI100 := 3, RTD_NI1000 := 4
);
END_TYPE

TYPE ST_AtcNtcModel : (NTC_BETA := 0, NTC_SH := 1);
END_TYPE

// F_AtcTcEMF — thermocouple emf in mV for a junction
// temperature (ITS-90/NIST reference function, ref junction
// at 0 degC). Kind selects B=0,E=1,J=2,K=3,N=4,R=5,S=6,T=7.
// Returns -1.0E+30 when TempC is outside the type range.
FUNCTION F_AtcTcEMF : LREAL
VAR_INPUT
    Kind : ST_AtcTcType; // thermocouple type — TC_B..TC_T (0..7)
    TempC : LREAL;       // junction temperature degC — per-type range
END_VAR
VAR
    c : ARRAY[0..14] OF LREAL;
    n : DINT;
    t : LREAL;
    s : LREAL;
    i : DINT;
    ok : BOOL;
    d : LREAL;
END_VAR
    ok := TRUE;
    t := TempC;
    n := 0;
    IF Kind = TC_B THEN
        IF t < 0.0 OR t > 1820.0 THEN
            ok := FALSE;
        ELSIF t <= 630.615 THEN
            n := 7;
            c[0] := 0.0; c[1] := -0.00024650818346; c[2] := 5.9040421171e-06; c[3] := -1.3257931636e-09; c[4] := 1.5668291901e-12;
            c[5] := -1.694452924e-15; c[6] := 6.2990347094e-19;
        ELSE
            n := 9;
            c[0] := -3.8938168621; c[1] := 0.02857174747; c[2] := -8.4885104785e-05; c[3] := 1.5785280164e-07; c[4] := -1.6835344864e-10;
            c[5] := 1.1109794013e-13; c[6] := -4.4515431033e-17; c[7] := 9.8975640821e-21; c[8] := -9.3791330289e-25;
        END_IF;
    ELSIF Kind = TC_E THEN
        IF t < -270.0 OR t > 1000.0 THEN
            ok := FALSE;
        ELSIF t <= 0.0 THEN
            n := 14;
            c[0] := 0.0; c[1] := 0.058665508708; c[2] := 4.5410977124e-05; c[3] := -7.7998048686e-07; c[4] := -2.5800160843e-08;
            c[5] := -5.9452583057e-10; c[6] := -9.3214058667e-12; c[7] := -1.0287605534e-13; c[8] := -8.0370123621e-16; c[9] := -4.3979497391e-18;
            c[10] := -1.6414776355e-20; c[11] := -3.9673619516e-23; c[12] := -5.5827328721e-26; c[13] := -3.4657842013e-29;
        ELSE
            n := 11;
            c[0] := 0.0; c[1] := 0.05866550871; c[2] := 4.5032275582e-05; c[3] := 2.8908407212e-08; c[4] := -3.3056896652e-10;
            c[5] := 6.502440327e-13; c[6] := -1.9197495504e-16; c[7] := -1.2536600497e-18; c[8] := 2.1489217569e-21; c[9] := -1.4388041782e-24;
            c[10] := 3.5960899481e-28;
        END_IF;
    ELSIF Kind = TC_J THEN
        IF t < -210.0 OR t > 1200.0 THEN
            ok := FALSE;
        ELSIF t <= 760.0 THEN
            n := 9;
            c[0] := 0.0; c[1] := 0.050381187815; c[2] := 3.047583693e-05; c[3] := -8.568106572e-08; c[4] := 1.3228195295e-10;
            c[5] := -1.7052958337e-13; c[6] := 2.0948090697e-16; c[7] := -1.2538395336e-19; c[8] := 1.5631725697e-23;
        ELSE
            n := 6;
            c[0] := 296.45625681; c[1] := -1.4976127786; c[2] := 0.0031787103924; c[3] := -3.1847686701e-06; c[4] := 1.5720819004e-09;
            c[5] := -3.0691369056e-13;
        END_IF;
    ELSIF Kind = TC_K THEN
        IF t < -270.0 OR t > 1372.0 THEN
            ok := FALSE;
        ELSIF t <= 0.0 THEN
            n := 11;
            c[0] := 0.0; c[1] := 0.039450128025; c[2] := 2.3622373598e-05; c[3] := -3.2858906784e-07; c[4] := -4.9904828777e-09;
            c[5] := -6.7509059173e-11; c[6] := -5.7410327428e-13; c[7] := -3.1088872894e-15; c[8] := -1.0451609365e-17; c[9] := -1.9889266878e-20;
            c[10] := -1.6322697486e-23;
        ELSE
            n := 10;
            c[0] := -0.017600413686; c[1] := 0.038921204975; c[2] := 1.8558770032e-05; c[3] := -9.9457592874e-08; c[4] := 3.1840945719e-10;
            c[5] := -5.6072844889e-13; c[6] := 5.6075059059e-16; c[7] := -3.2020720003e-19; c[8] := 9.7151147152e-23; c[9] := -1.2104721275e-26;
        END_IF;
    ELSIF Kind = TC_N THEN
        IF t < -270.0 OR t > 1300.0 THEN
            ok := FALSE;
        ELSIF t <= 0.0 THEN
            n := 9;
            c[0] := 0.0; c[1] := 0.026159105962; c[2] := 1.0957484228e-05; c[3] := -9.3841111554e-08; c[4] := -4.6412039759e-11;
            c[5] := -2.6303357716e-12; c[6] := -2.2653438003e-14; c[7] := -7.6089300791e-17; c[8] := -9.3419667835e-20;
        ELSE
            n := 11;
            c[0] := 0.0; c[1] := 0.025929394601; c[2] := 1.571014188e-05; c[3] := 4.3825627237e-08; c[4] := -2.5261169794e-10;
            c[5] := 6.4311819339e-13; c[6] := -1.0063471519e-15; c[7] := 9.9745338992e-19; c[8] := -6.0863245607e-22; c[9] := 2.0849229339e-25;
            c[10] := -3.0682196151e-29;
        END_IF;
    ELSIF Kind = TC_R THEN
        IF t < -50.0 OR t > 1768.1 THEN
            ok := FALSE;
        ELSIF t <= 1064.18 THEN
            n := 10;
            c[0] := 0.0; c[1] := 0.00528961729765; c[2] := 1.39166589782e-05; c[3] := -2.38855693017e-08; c[4] := 3.56916001063e-11;
            c[5] := -4.62347666298e-14; c[6] := 5.00777441034e-17; c[7] := -3.73105886191e-20; c[8] := 1.57716482367e-23; c[9] := -2.81038625251e-27;
        ELSIF t <= 1664.5 THEN
            n := 6;
            c[0] := 2.95157925316; c[1] := -0.00252061251332; c[2] := 1.59564501865e-05; c[3] := -7.64085947576e-09; c[4] := 2.05305291024e-12;
            c[5] := -2.93359668173e-16;
        ELSE
            n := 5;
            c[0] := 152.232118209; c[1] := -0.268819888545; c[2] := 0.000171280280471; c[3] := -3.45895706453e-08; c[4] := -9.34633971046e-15;
        END_IF;
    ELSIF Kind = TC_S THEN
        IF t < -50.0 OR t > 1768.1 THEN
            ok := FALSE;
        ELSIF t <= 1064.18 THEN
            n := 9;
            c[0] := 0.0; c[1] := 0.00540313308631; c[2] := 1.2593428974e-05; c[3] := -2.32477968689e-08; c[4] := 3.22028823036e-11;
            c[5] := -3.31465196389e-14; c[6] := 2.55744251786e-17; c[7] := -1.25068871393e-20; c[8] := 2.71443176145e-24;
        ELSIF t <= 1664.5 THEN
            n := 5;
            c[0] := 1.32900444085; c[1] := 0.00334509311344; c[2] := 6.54805192818e-06; c[3] := -1.64856259209e-09; c[4] := 1.29989605174e-14;
        ELSE
            n := 5;
            c[0] := 146.628232636; c[1] := -0.258430516752; c[2] := 0.000163693574641; c[3] := -3.30439046987e-08; c[4] := -9.43223690612e-15;
        END_IF;
    ELSIF Kind = TC_T THEN
        IF t < -270.0 OR t > 400.0 THEN
            ok := FALSE;
        ELSIF t <= 0.0 THEN
            n := 15;
            c[0] := 0.0; c[1] := 0.038748106364; c[2] := 4.4194434347e-05; c[3] := 1.1844323105e-07; c[4] := 2.0032973554e-08;
            c[5] := 9.0138019559e-10; c[6] := 2.2651156593e-11; c[7] := 3.6071154205e-13; c[8] := 3.8493939883e-15; c[9] := 2.8213521925e-17;
            c[10] := 1.4251594779e-19; c[11] := 4.8768662286e-22; c[12] := 1.079553927e-24; c[13] := 1.3945027062e-27; c[14] := 7.9795153927e-31;
        ELSE
            n := 9;
            c[0] := 0.0; c[1] := 0.038748106364; c[2] := 3.329222788e-05; c[3] := 2.0618243404e-07; c[4] := -2.1882256846e-09;
            c[5] := 1.0996880928e-11; c[6] := -3.0815758772e-14; c[7] := 4.547913529e-17; c[8] := -2.7512901673e-20;
        END_IF;
    ELSE
        ok := FALSE;
    END_IF;
    IF NOT ok THEN
        F_AtcTcEMF := -1.0E30;
    ELSE
        s := c[n - 1];
        FOR i := n - 2 TO 0 BY -1 DO
            s := s * t + c[i];
        END_FOR;
        IF Kind = TC_K AND t > 0.0 THEN
            d := t - 126.9686;
            s := s + 0.1185976 * F_AtcExp(-0.0001183432 * d * d);
        END_IF;
        F_AtcTcEMF := s;
    END_IF;
END_FUNCTION

// F_AtcTcTemp — thermocouple temperature in degC from a
// measured emf in mV (ITS-90/NIST inverse polynomial).
// ColdJ is the cold/reference junction temperature in degC
// (0 = reference at 0 degC). Returns -1.0E+30 when the
// compensated emf falls outside the type table range.
FUNCTION F_AtcTcTemp : LREAL
VAR_INPUT
    Kind : ST_AtcTcType; // thermocouple type — TC_B..TC_T (0..7)
    Emf : LREAL;        // measured emf in mV
    ColdJ : LREAL := 0.0; // cold junction degC — 0 = 0 degC reference
END_VAR
VAR
    c : ARRAY[0..10] OF LREAL;
    n : DINT;
    e : LREAL;
    ec : LREAL;
    s : LREAL;
    i : DINT;
    ok : BOOL;
END_VAR
    ok := TRUE;
    ec := F_AtcTcEMF(Kind, ColdJ);
    IF ec <= -1.0E29 THEN
        ok := FALSE;
        e := 0.0;
    ELSE
        e := Emf + ec;
    END_IF;
    n := 0;
    IF Kind = TC_B THEN
        IF e < 0.291 OR e > 13.82 THEN
            ok := FALSE;
        ELSIF e <= 2.431 THEN
            n := 9;
            c[0] := 98.423321; c[1] := 699.715; c[2] := -847.65304; c[3] := 1005.2644; c[4] := -833.45952;
            c[5] := 455.08542; c[6] := -155.23037; c[7] := 29.88675; c[8] := -2.474286;
        ELSE
            n := 9;
            c[0] := 213.15071; c[1] := 285.10504; c[2] := -52.742887; c[3] := 9.9160804; c[4] := -1.2965303;
            c[5] := 0.1119587; c[6] := -0.0060625199; c[7] := 0.00018661696; c[8] := -2.4878585e-06;
        END_IF;
    ELSIF Kind = TC_E THEN
        IF e < -8.825 OR e > 76.373 THEN
            ok := FALSE;
        ELSIF e <= 0.0 THEN
            n := 10;
            c[0] := 0.0; c[1] := 16.977288; c[2] := -0.4351497; c[3] := -0.15859697; c[4] := -0.092502871;
            c[5] := -0.026084314; c[6] := -0.0041360199; c[7] := -0.0003403403; c[8] := -1.156489e-05; c[9] := 0.0;
        ELSE
            n := 10;
            c[0] := 0.0; c[1] := 17.057035; c[2] := -0.23301759; c[3] := 0.0065435585; c[4] := -7.3562749e-05;
            c[5] := -1.7896001e-06; c[6] := 8.4036165e-08; c[7] := -1.3735879e-09; c[8] := 1.0629823e-11; c[9] := -3.2447087e-14;
        END_IF;
    ELSIF Kind = TC_J THEN
        IF e < -8.095 OR e > 69.553 THEN
            ok := FALSE;
        ELSIF e <= 0.0 THEN
            n := 9;
            c[0] := 0.0; c[1] := 19.528268; c[2] := -1.2286185; c[3] := -1.0752178; c[4] := -0.59086933;
            c[5] := -0.17256713; c[6] := -0.028131513; c[7] := -0.002396337; c[8] := -8.3823321e-05;
        ELSIF e <= 42.919 THEN
            n := 9;
            c[0] := 0.0; c[1] := 19.78425; c[2] := -0.2001204; c[3] := 0.01036969; c[4] := -0.0002549687;
            c[5] := 3.585153e-06; c[6] := -5.344285e-08; c[7] := 5.09989e-10; c[8] := 0.0;
        ELSE
            n := 9;
            c[0] := -3113.58187; c[1] := 300.543684; c[2] := -9.9477323; c[3] := 0.17027663; c[4] := -0.00143033468;
            c[5] := 4.73886084e-06; c[6] := 0.0; c[7] := 0.0; c[8] := 0.0;
        END_IF;
    ELSIF Kind = TC_K THEN
        IF e < -5.891 OR e > 54.886 THEN
            ok := FALSE;
        ELSIF e <= 0.0 THEN
            n := 10;
            c[0] := 0.0; c[1] := 25.173462; c[2] := -1.1662878; c[3] := -1.0833638; c[4] := -0.8977354;
            c[5] := -0.37342377; c[6] := -0.086632643; c[7] := -0.010450598; c[8] := -0.00051920577; c[9] := 0.0;
        ELSIF e <= 20.644 THEN
            n := 10;
            c[0] := 0.0; c[1] := 25.08355; c[2] := 0.07860106; c[3] := -0.2503131; c[4] := 0.0831527;
            c[5] := -0.01228034; c[6] := 0.0009804036; c[7] := -4.41303e-05; c[8] := 1.057734e-06; c[9] := -1.052755e-08;
        ELSE
            n := 10;
            c[0] := -131.8058; c[1] := 48.30222; c[2] := -1.646031; c[3] := 0.05464731; c[4] := -0.0009650715;
            c[5] := 8.802193e-06; c[6] := -3.11081e-08; c[7] := 0.0; c[8] := 0.0; c[9] := 0.0;
        END_IF;
    ELSIF Kind = TC_N THEN
        IF e < -3.99 OR e > 47.513 THEN
            ok := FALSE;
        ELSIF e <= 0.0 THEN
            n := 10;
            c[0] := 0.0; c[1] := 38.436847; c[2] := 1.1010485; c[3] := 5.2229312; c[4] := 7.2060525;
            c[5] := 5.8488586; c[6] := 2.7754916; c[7] := 0.77075166; c[8] := 0.11582665; c[9] := 0.0073138868;
        ELSIF e <= 20.613 THEN
            n := 10;
            c[0] := 0.0; c[1] := 38.6896; c[2] := -1.08267; c[3] := 0.0470205; c[4] := -2.12169e-06;
            c[5] := -0.000117272; c[6] := 5.3928e-06; c[7] := -7.98156e-08; c[8] := 0.0; c[9] := 0.0;
        ELSE
            n := 10;
            c[0] := 19.72485; c[1] := 33.00943; c[2] := -0.3915159; c[3] := 0.009855391; c[4] := -0.0001274371;
            c[5] := 7.767022e-07; c[6] := 0.0; c[7] := 0.0; c[8] := 0.0; c[9] := 0.0;
        END_IF;
    ELSIF Kind = TC_R THEN
        IF e < -0.226 OR e > 21.103 THEN
            ok := FALSE;
        ELSIF e <= 1.923 THEN
            n := 11;
            c[0] := 0.0; c[1] := 188.9138; c[2] := -93.83529; c[3] := 130.68619; c[4] := -227.0358;
            c[5] := 351.45659; c[6] := -389.539; c[7] := 282.39471; c[8] := -126.07281; c[9] := 31.353611;
            c[10] := -3.3187769;
        ELSIF e <= 13.228 THEN
            n := 11;
            c[0] := 13.34584505; c[1] := 147.2644573; c[2] := -18.44024844; c[3] := 4.031129726; c[4] := -0.624942836;
            c[5] := 0.06468412046; c[6] := -0.004458750426; c[7] := 0.0001994710149; c[8] := -5.31340179e-06; c[9] := 6.481976217e-08;
            c[10] := 0.0;
        ELSIF e <= 19.739 THEN
            n := 11;
            c[0] := -81.99599416; c[1] := 155.3962042; c[2] := -8.342197663; c[3] := 0.4279433549; c[4] := -0.0119157791;
            c[5] := 0.0001492290091; c[6] := 0.0; c[7] := 0.0; c[8] := 0.0; c[9] := 0.0;
            c[10] := 0.0;
        ELSE
            n := 11;
            c[0] := 34061.77836; c[1] := -7023.729171; c[2] := 558.2903813; c[3] := -19.52394635; c[4] := 0.2560740231;
            c[5] := 0.0; c[6] := 0.0; c[7] := 0.0; c[8] := 0.0; c[9] := 0.0;
            c[10] := 0.0;
        END_IF;
    ELSIF Kind = TC_S THEN
        IF e < -0.235 OR e > 18.693 THEN
            ok := FALSE;
        ELSIF e <= 1.874 THEN
            n := 10;
            c[0] := 0.0; c[1] := 184.94946; c[2] := -80.0504062; c[3] := 102.23743; c[4] := -152.248592;
            c[5] := 188.821343; c[6] := -159.085941; c[7] := 82.302788; c[8] := -23.4181944; c[9] := 2.7978626;
        ELSIF e <= 11.95 THEN
            n := 10;
            c[0] := 12.91507177; c[1] := 146.6298863; c[2] := -15.34713402; c[3] := 3.145945973; c[4] := -0.4163257839;
            c[5] := 0.03187963771; c[6] := -0.0012916375; c[7] := 2.183475087e-05; c[8] := -1.447379511e-07; c[9] := 8.211272125e-09;
        ELSIF e <= 17.536 THEN
            n := 10;
            c[0] := -80.87801117; c[1] := 162.1573104; c[2] := -8.536869453; c[3] := 0.4719686976; c[4] := -0.01441693666;
            c[5] := 0.000208161889; c[6] := 0.0; c[7] := 0.0; c[8] := 0.0; c[9] := 0.0;
        ELSE
            n := 10;
            c[0] := 53338.75126; c[1] := -12358.92298; c[2] := 1092.657613; c[3] := -42.65693686; c[4] := 0.624720542;
            c[5] := 0.0; c[6] := 0.0; c[7] := 0.0; c[8] := 0.0; c[9] := 0.0;
        END_IF;
    ELSIF Kind = TC_T THEN
        IF e < -5.603 OR e > 20.872 THEN
            ok := FALSE;
        ELSIF e <= 0.0 THEN
            n := 8;
            c[0] := 0.0; c[1] := 25.949192; c[2] := -0.21316967; c[3] := 0.79018692; c[4] := 0.42527777;
            c[5] := 0.13304473; c[6] := 0.020241446; c[7] := 0.0012668171;
        ELSE
            n := 8;
            c[0] := 0.0; c[1] := 25.928; c[2] := -0.7602961; c[3] := 0.04637791; c[4] := -0.002165394;
            c[5] := 6.048144e-05; c[6] := -7.293422e-07; c[7] := 0.0;
        END_IF;
    ELSE
        ok := FALSE;
    END_IF;
    IF NOT ok THEN
        F_AtcTcTemp := -1.0E30;
    ELSE
        s := c[n - 1];
        FOR i := n - 2 TO 0 BY -1 DO
            s := s * e + c[i];
        END_FOR;
        F_AtcTcTemp := s;
    END_IF;
END_FUNCTION

// F_AtcTcTempFast — fast spline inverse thermocouple conversion:
// temperature in degC from measured emf, mixed pow/sqrt-fold
// spline elements fitted to the inverse of the ITS-90 forward
// reference. Tables generated by Tether
// tools/control/fit_tc_spline.py (float32-certified <= 1e-3 degC
// over the full range; here evaluated in LREAL, so the
// float64-level error of ~3e-4 degC applies) — do not edit the
// coefficients by hand. Returns -1.0E+30 on out-of-range input.
// Unlike the NIST inverse in F_AtcTcTemp, coverage extends to
// the full forward range of every type (cryogenic end included).
FUNCTION F_AtcTcTempFast : LREAL
VAR_INPUT
    Kind : ST_AtcTcType; // thermocouple type — TC_B..TC_T (0..7)
    Emf : LREAL;        // measured emf in mV
    ColdJ : LREAL := 0.0; // cold junction degC — 0 = 0 degC reference
END_VAR
VAR
    c : ARRAY[0..14] OF LREAL;
    n : DINT;
    e : LREAL;
    ec : LREAL;
    z : LREAL;
    x : LREAL;
    s : LREAL;
    k1 : LREAL;
    k0 : LREAL;
    ef : LREAL;
    tmid : LREAL;
    tscale : LREAL;
    i : DINT;
    ok : BOOL;
    sq : BOOL;
END_VAR
    ok := TRUE;
    ec := F_AtcTcEMF(Kind, ColdJ);
    IF ec <= -1.0E29 THEN
        ok := FALSE;
        e := 0.0;
    ELSE
        e := Emf + ec;
    END_IF;
    n := 0; sq := FALSE; ef := 0.0;
    k1 := 0.0; k0 := 0.0; tmid := 0.0; tscale := 1.0;
    IF Kind = TC_B THEN
        IF e < 9.30992843e-7 OR e > 1.382028022e1 THEN
            ok := FALSE;
        ELSIF e <= 1.978352724e0 THEN
            n := 7;
            sq := TRUE; ef := -2.584971988e-3;
            k1 := 1.474277973e0; k0 := -1.074984193e0;
            tmid := 3.3637583e2; tscale := 2.9423583e2;
            c[0] := -1.927405535e-2; c[1] := 9.994251021e-1; c[2] := 1.777573194e-2; c[3] := 8.09329096e-4;
            c[4] := 1.549925252e-3; c[5] := -2.345007957e-4; c[6] := -5.15372898e-5;
        ELSE
            n := 13;
            sq := TRUE; ef := -2.584971988e-3;
            k1 := 8.656383157e-1; k0 := -2.218366623e0;
            tmid := 1.225310275e3; tscale := 5.946897254e2;
            c[0] := -7.875237259e-2; c[1] := 9.726771364e-1; c[2] := 6.355342516e-2; c[3] := 1.743429317e-2;
            c[4] := 1.46894829e-2; c[5] := 1.117598731e-2; c[6] := -1.388027739e-3; c[7] := -1.019386693e-3;
            c[8] := 1.870497431e-3; c[9] := -3.902777147e-4; c[10] := -2.958614543e-4; c[11] := 1.221882599e-4;
            c[12] := 3.228455311e-4;
        END_IF;
    ELSIF Kind = TC_E THEN
        IF e < -9.834951856e0 OR e > 7.637282745e1 THEN
            ok := FALSE;
        ELSIF e <= -1.456208655e-1 THEN
            n := 15;
            sq := TRUE; ef := -9.837268648e0;
            k1 := 6.525290608e-1; k0 := -1.031414986e0;
            tmid := -1.362436e2; tscale := 1.337564e2;
            c[0] := -1.151799911e-1; c[1] := 1.008850817e0; c[2] := 1.124697011e-1; c[3] := -1.099866213e-2;
            c[4] := 8.744872601e-3; c[5] := -1.628558e-2; c[6] := -2.123968168e-3; c[7] := 5.344800896e-2;
            c[8] := -4.002763742e-2; c[9] := -2.297358257e-2; c[10] := 4.511383546e-2; c[11] := -2.875275713e-2;
            c[12] := -2.886475381e-3; c[13] := 1.671100606e-2; c[14] := -6.11092373e-3;
        ELSIF e <= -2.551941035e-4 THEN
            n := 3;
            sq := FALSE;
            k1 := 1.379361153e1; k0 := 1.003520012e0;
            tmid := -1.2426e0; tscale := 1.23825e0;
            c[0] := 1.016333432e-3; c[1] := 9.999951511e-1; c[2] := -1.016493671e-3;
        ELSIF e <= 7.377009522e1 THEN
            n := 15;
            sq := TRUE; ef := -9.837268648e0;
            k1 := 3.329312801e-1; k0 := -2.044225931e0;
            tmid := 4.827163e2; tscale := 4.827143e2;
            c[0] := -1.994080681e-1; c[1] := 9.570160669e-1; c[2] := 1.882859764e-1; c[3] := 3.59015295e-2;
            c[4] := 1.780815234e-2; c[5] := 2.480659204e-2; c[6] := -5.650080007e-3; c[7] := -2.204189847e-2;
            c[8] := -9.845309627e-3; c[9] := -1.664038026e-2; c[10] := -1.003700683e-4; c[11] := 3.54888459e-2;
            c[12] := 1.904286242e-2; c[13] := -1.453032579e-2; c[14] := -1.013297162e-2;
        ELSE
            n := 4;
            sq := FALSE;
            k1 := 7.685651779e-1; k0 := -5.769749451e1;
            tmid := 9.82718475e2; tscale := 1.7281525e1;
            c[0] := -1.233880632e-3; c[1] := 1.000301908e0; c[2] := 1.239237381e-3; c[3] := -3.015659956e-4;
        END_IF;
    ELSIF Kind = TC_J THEN
        IF e < -8.095380649e0 OR e > 6.955318079e1 THEN
            ok := FALSE;
        ELSIF e <= 3.678140634e1 THEN
            n := 15;
            sq := TRUE; ef := -8.656743312e0;
            k1 := 3.338039815e-1; k0 := -1.250100017e0;
            tmid := 2.258733e2; tscale := 4.358733e2;
            c[0] := -2.845882629e-1; c[1] := 9.462656567e-1; c[2] := 2.992750402e-1; c[3] := 8.467726006e-2;
            c[4] := 1.589520067e-2; c[5] := -1.041503263e-2; c[6] := -2.210193405e-2; c[7] := -2.014552021e-2;
            c[8] := -2.178216699e-2; c[9] := -2.580624063e-2; c[10] := 3.370682465e-3; c[11] := 3.644565902e-2;
            c[12] := 1.73986166e-2; c[13] := -1.102205096e-2; c[14] := -7.46759559e-3;
        ELSIF e <= 4.29183473e1 THEN
            n := 5;
            sq := FALSE;
            k1 := 3.25917989e-1; k0 := -1.298786163e1;
            tmid := 7.10874525e2; tscale := 4.9120875e1;
            c[0] := 1.312224703e-2; c[1] := 9.985371028e-1; c[2] := -1.338612569e-2; c[3] := 1.46237216e-3;
            c[4] := 2.637464774e-4;
        ELSE
            n := 11;
            sq := FALSE;
            k1 := 7.509091496e-2; k0 := -4.222811699e0;
            tmid := 9.80001225e2; tscale := 2.19998775e2;
            c[0] := -3.998738317e-2; c[1] := 1.008094118e0; c[2] := 5.568052336e-2; c[3] := -1.664760066e-2;
            c[4] := -2.037968201e-2; c[5] := 7.978725526e-3; c[6] := 6.300758751e-3; c[7] := 4.824264934e-4;
            c[8] := -1.877181461e-3; c[9] := 9.216697207e-5; c[10] := 2.630417714e-4;
        END_IF;
    ELSIF Kind = TC_K THEN
        IF e < -6.457738953e0 OR e > 5.488636503e1 THEN
            ok := FALSE;
        ELSIF e <= -2.953074914e0 THEN
            n := 15;
            sq := TRUE; ef := -6.459446151e0;
            k1 := 1.092179775e0; k0 := -1.045140147e0;
            tmid := -1.755029e2; tscale := 9.44971e1;
            c[0] := -4.387096769e-2; c[1] := 9.833580456e-1; c[2] := 5.929567789e-2; c[3] := -1.264730049e-3;
            c[4] := -2.759618416e-3; c[5] := 1.453210781e-2; c[6] := -1.176227582e-2; c[7] := -1.113486693e-2;
            c[8] := 1.14880455e-2; c[9] := 3.115439856e-2; c[10] := -2.629577141e-2; c[11] := -3.05020606e-2;
            c[12] := 2.519167137e-2; c[13] := 1.385536352e-2; c[14] := -1.128532884e-2;
        ELSIF e <= -2.343329269e-4 THEN
            n := 6;
            sq := FALSE;
            k1 := 6.773754954e-1; k0 := 1.000158787e0;
            tmid := -4.0501765e1; tscale := 4.0495825e1;
            c[0] := 4.629596936e-2; c[1] := 9.909783619e-1; c[2] := -4.48990314e-2; c[3] := 8.376782775e-3;
            c[4] := -1.399571216e-3; c[5] := 6.429911364e-4;
        ELSIF e <= 1.519531442e1 THEN
            n := 15;
            sq := TRUE; ef := -6.459446151e0;
            k1 := 9.47011888e-1; k0 := -3.406888962e0;
            tmid := 1.8574531e2; tscale := 1.8574304e2;
            c[0] := -1.463309795e-1; c[1] := 1.019402614e0; c[2] := 1.87606756e-1; c[3] := -6.422040284e-2;
            c[4] := -1.213311503e-1; c[5] := 1.022205182e-1; c[6] := 2.199006413e-1; c[7] := -1.062029596e-1;
            c[8] := -3.116253631e-1; c[9] := 7.381654394e-2; c[10] := 2.948509178e-1; c[11] := -3.085186892e-2;
            c[12] := -1.606210772e-1; c[13] := 5.835642661e-3; c[14] := 3.755174303e-2;
        ELSE
            n := 13;
            sq := FALSE;
            k1 := 5.038963258e-2; k0 := -1.765703678e0;
            tmid := 8.7174828e2; tscale := 5.0025172e2;
            c[0] := -5.689137871e-2; c[1] := 9.777472885e-1; c[2] := 5.870179671e-2; c[3] := 1.03661054e-2;
            c[4] := -7.739938231e-3; c[5] := 1.631741045e-2; c[6] := 1.010383273e-2; c[7] := -3.575629611e-3;
            c[8] := -4.709627542e-3; c[9] := -4.79536374e-4; c[10] := 1.023215974e-3; c[11] := -3.757717001e-4;
            c[12] := -4.879432616e-4;
        END_IF;
    ELSIF Kind = TC_N THEN
        IF e < -4.345136447e0 OR e > 4.751277318e1 THEN
            ok := FALSE;
        ELSIF e <= -1.857290999e-4 THEN
            n := 13;
            sq := TRUE; ef := -4.34563462e0;
            k1 := 9.698230624e-1; k0 := -1.021667957e0;
            tmid := -1.3500355e2; tscale := 1.3499645e2;
            c[0] := -6.563039218e-2; c[1] := 9.632803219e-1; c[2] := 6.850860509e-2; c[3] := 2.171425893e-2;
            c[4] := 4.106669305e-3; c[5] := 1.202823986e-2; c[6] := -4.273343058e-3; c[7] := 3.843719148e-3;
            c[8] := -3.254470467e-3; c[9] := -4.260498995e-3; c[10] := 2.722255199e-3; c[11] := 3.393019692e-3;
            c[12] := -2.178650277e-3;
        ELSIF e <= 4.443312296e1 THEN
            n := 15;
            sq := TRUE; ef := -4.34563462e0;
            k1 := 4.08200264e-1; k0 := -1.850943804e0;
            tmid := 6.0790475e2; tscale := 6.07904e2;
            c[0] := -2.004362794e-1; c[1] := 9.581137776e-1; c[2] := 1.878119434e-1; c[3] := 3.95033545e-2;
            c[4] := 1.746827564e-2; c[5] := 4.464310862e-3; c[6] := -1.860484641e-2; c[7] := -9.862754306e-3;
            c[8] := 1.527871537e-2; c[9] := 2.19686611e-2; c[10] := 4.747928906e-3; c[11] := -2.025832345e-2;
            c[12] := -9.956345288e-3; c[13] := 6.070640985e-3; c[14] := 3.690447252e-3;
        ELSE
            n := 5;
            sq := FALSE;
            k1 := 6.494859457e-1; k0 := -2.985887909e1;
            tmid := 1.2579083e3; tscale := 4.20917e1;
            c[0] := -6.920658535e-3; c[1] := 9.992014349e-1; c[2] := 6.757851506e-3; c[3] := 7.96832228e-4;
            c[4] := 1.625806161e-4;
        END_IF;
    ELSIF Kind = TC_R THEN
        IF e < -2.264661882e-1 OR e > 2.110270335e1 THEN
            ok := FALSE;
        ELSIF e <= 1.136370606e1 THEN
            n := 13;
            sq := TRUE; ef := -3.87846285e-1;
            k1 := 6.608662009e-1; k0 := -1.265484929e0;
            tmid := 5.070885662e2; tscale := 5.570885662e2;
            c[0] := -2.14579469e-1; c[1] := 1.009566169e0; c[2] := 2.414782776e-1; c[3] := -6.003162269e-3;
            c[4] := -3.975840306e-2; c[5] := -1.529868216e-2; c[6] := 1.416913661e-2; c[7] := 2.039882319e-2;
            c[8] := 2.105585238e-3; c[9] := -1.114572787e-2; c[10] := -5.076561621e-3; c[11] := 2.482690105e-3;
            c[12] := 1.661613775e-3;
        ELSIF e <= 1.973876842e1 THEN
            n := 7;
            sq := FALSE;
            k1 := 2.388076931e-1; k0 := -3.713769674e0;
            tmid := 1.364340897e3; tscale := 3.001546742e2;
            c[0] := 3.534545383e-3; c[1] := 9.877103724e-1; c[2] := -3.226408659e-3; c[3] := 1.164589136e-2;
            c[4] := -2.800131807e-4; c[5] := 6.430653297e-4; c[6] := -2.807983954e-5;
        ELSE
            n := 6;
            sq := FALSE;
            k1 := 1.466480613e0; k0 := -2.994670486e1;
            tmid := 1.716302331e3; tscale := 5.1797669e1;
            c[0] := -2.726231762e-2; c[1] := 9.915278035e-1; c[2] := 2.619310516e-2; c[3] := 8.206322048e-3;
            c[4] := 1.067570772e-3; c[5] := 2.654829359e-4;
        END_IF;
    ELSIF Kind = TC_S THEN
        IF e < -2.355560715e-1 OR e > 1.869354233e1 THEN
            ok := FALSE;
        ELSIF e <= 1.033417071e1 THEN
            n := 13;
            sq := TRUE; ef := -4.31520106e-1;
            k1 := 7.046144009e-1; k0 := -1.311918259e0;
            tmid := 5.070885662e2; tscale := 5.570885662e2;
            c[0] := -2.344891676e-1; c[1] := 1.000820433e0; c[2] := 2.653541997e-1; c[3] := 6.945220703e-3;
            c[4] := -4.026396233e-2; c[5] := -2.008751024e-2; c[6] := 4.286876417e-3; c[7] := 1.694221799e-2;
            c[8] := 1.107069869e-2; c[9] := -4.067303691e-3; c[10] := -7.012475285e-3; c[11] := -5.530885701e-4;
            c[12] := 1.053960187e-3;
        ELSIF e <= 1.753590547e1 THEN
            n := 6;
            sq := FALSE;
            k1 := 2.777149975e-1; k0 := -3.869983673e0;
            tmid := 1.364340897e3; tscale := 3.001546742e2;
            c[0] := -1.315434685e-3; c[1] := 9.882880914e-1; c[2] := 1.266529497e-3; c[3] := 1.129501547e-2;
            c[4] := 4.881597093e-5; c[5] := 4.162581277e-4;
        ELSE
            n := 6;
            sq := FALSE;
            k1 := 1.727817535e0; k0 := -3.129902649e1;
            tmid := 1.716302331e3; tscale := 5.1797669e1;
            c[0] := -3.038487291e-2; c[1] := 9.903043387e-1; c[2] := 2.90292987e-2; c[3] := 9.342587354e-3;
            c[4] := 1.353179635e-3; c[5] := 3.52467906e-4;
        END_IF;
    ELSIF Kind = TC_T THEN
        IF e < -6.257506038e0 OR e > 2.087197105e1 THEN
            ok := FALSE;
        ELSIF e <= -4.315008364e0 THEN
            n := 15;
            sq := TRUE; ef := -6.258725337e0;
            k1 := 1.471410751e0; k0 := -1.051400423e0;
            tmid := -2.028191e2; tscale := 6.71809e1;
            c[0] := -1.015883072e-1; c[1] := 1.00724914e0; c[2] := 1.249828255e-1; c[3] := -1.348603088e-2;
            c[4] := -6.114193486e-2; c[5] := 4.004308799e-2; c[6] := 4.503900764e-2; c[7] := -7.263011532e-3;
            c[8] := -6.487196366e-2; c[9] := -5.893843332e-2; c[10] := 1.274504504e-1; c[11] := 3.543255236e-2;
            c[12] := -9.058886901e-2; c[13] := -3.03506948e-3; c[14] := 2.071742413e-2;
        ELSIF e <= -1.937405207e-6 THEN
            n := 11;
            sq := FALSE;
            k1 := 4.635074139e-1; k0 := 1.000000954e0;
            tmid := -6.781745e1; tscale := 6.78174e1;
            c[0] := 1.131443871e-1; c[1] := 9.691479884e-1; c[2] := -1.035151813e-1; c[3] := 2.821005784e-2;
            c[4] := -6.524732612e-3; c[5] := 4.356609742e-5; c[6] := -5.506917787e-3; c[7] := 3.572338385e-3;
            c[8] := 3.542188712e-3; c[9] := -9.740264614e-4; c[10] := -1.139759692e-3;
        ELSE
            n := 13;
            sq := FALSE;
            k1 := 9.582287818e-2; k0 := -1.000012279e0;
            tmid := 2.0000165e2; tscale := 1.9999835e2;
            c[0] := 1.067900696e-1; c[1] := 9.604774701e-1; c[2] := -9.102842191e-2; c[3] := 3.321958172e-2;
            c[4] := -8.42756783e-3; c[5] := 1.275253653e-3; c[6] := -8.70391609e-3; c[7] := 2.360583769e-3;
            c[8] := 2.494413595e-3; c[9] := 8.390122702e-3; c[10] := -5.133188258e-3; c[11] := -5.722126213e-3;
            c[12] := 4.008104463e-3;
        END_IF;
    ELSE
        ok := FALSE;
    END_IF;
    IF NOT ok THEN
        F_AtcTcTempFast := -1.0E30;
    ELSE
        z := e;
        IF sq THEN
            z := F_AtcSqrt(e - ef);
        END_IF;
        x := z * k1 + k0;
        s := c[n - 1];
        FOR i := n - 2 TO 0 BY -1 DO
            s := s * x + c[i];
        END_FOR;
        F_AtcTcTempFast := tmid + tscale * s;
    END_IF;
END_FUNCTION

// F_AtcTcTempExact — high-precision thermocouple inverse: safeguarded
// Newton iteration on the ITS-90 forward reference (F_AtcTcEMF),
// seeded with the F_AtcTcTempFast spline guess. Each iteration evaluates
// the forward emf and the Seebeck coefficient by central difference
// (h = 1e-3 degC, probes clamped to the bracket so the forward range
// checks never trip), takes a Newton step, and bisects whenever the
// step would leave the residual-sign bracket — convergence guaranteed
// on every monotone piece, ~2 iterations typical. float64 (LREAL)
// accuracy ~1e-10 degC typical, ~4e-8 worst at the cryogenic corner
// (forward-evaluation rounding floor / tiny Seebeck). Returns -1.0E+30
// on out-of-range input; type B emf <= 0 is the ambiguous dip -> sentinel.
FUNCTION F_AtcTcTempExact : LREAL
VAR_INPUT
    Kind : ST_AtcTcType; // thermocouple type — TC_B..TC_T (0..7)
    Emf : LREAL;        // measured emf in mV
    ColdJ : LREAL := 0.0; // cold junction degC — 0 = 0 degC reference
END_VAR
VAR
    e : LREAL;
    ec : LREAL;
    tLo : LREAL;
    tHi : LREAL;
    eLo : LREAL;
    eHi : LREAL;
    t : LREAL;
    tBest : LREAL;
    rBest : LREAL;
    eT : LREAL;
    se : LREAL;
    r : LREAL;
    ar : LREAL;
    tn : LREAL;
    tp0 : LREAL;
    tp1 : LREAL;
    h : LREAL;
    i : DINT;
    stall : DINT;
    ok : BOOL;
END_VAR
    ok := TRUE;
    ec := F_AtcTcEMF(Kind, ColdJ);
    IF ec <= -1.0E29 THEN
        ok := FALSE;
        e := 0.0;
    ELSE
        e := Emf + ec;
    END_IF;
    // type B: emf <= 0 is the non-monotone dip — physically ambiguous
    IF (Kind = TC_B) AND (e <= 0.0) THEN
        ok := FALSE;
    END_IF;
    tLo := 0.0; tHi := 0.0;
    IF Kind = TC_B THEN
        tLo := 42.1320996573; tHi := 1820.0;
    ELSIF Kind = TC_E THEN
        tLo := -270.0; tHi := 1000.0;
    ELSIF Kind = TC_J THEN
        tLo := -210.0; tHi := 1200.0;
    ELSIF Kind = TC_K THEN
        tLo := -270.0; tHi := 1372.0;
    ELSIF Kind = TC_N THEN
        tLo := -270.0; tHi := 1300.0;
    ELSIF Kind = TC_R THEN
        tLo := -50.0; tHi := 1768.1;
    ELSIF Kind = TC_S THEN
        tLo := -50.0; tHi := 1768.1;
    ELSIF Kind = TC_T THEN
        tLo := -270.0; tHi := 400.0;
    ELSE
        ok := FALSE;
    END_IF;
    IF ok THEN
        // bracket-end residuals bound the solvable emf range
        eLo := F_AtcTcEMF(Kind, tLo);
        eHi := F_AtcTcEMF(Kind, tHi);
        IF e < eLo - 1.0e-12 OR e > eHi + 1.0e-12 THEN
            ok := FALSE;
        END_IF;
    END_IF;
    IF NOT ok THEN
        F_AtcTcTempExact := -1.0E30;
        RETURN;
    END_IF;
    // spline predictor: within ~1e-3 degC, Newton needs 1-2 refinements
    t := F_AtcTcTempFast(Kind, Emf, ColdJ);
    IF t < -1.0E29 OR t <= tLo OR t >= tHi THEN
        t := 0.5 * (tLo + tHi);
    END_IF;
    tBest := t;
    rBest := 1.0E30;
    stall := 0;
    i := 0;
    WHILE i < 60 DO
        i := i + 1;
        // Seebeck via central difference, probes clamped to the bracket
        h := 1.0e-3;
        tp0 := t - h;
        tp1 := t + h;
        IF tp0 < tLo THEN tp0 := tLo; END_IF;
        IF tp1 > tHi THEN tp1 := tHi; END_IF;
        se := (F_AtcTcEMF(Kind, tp1) - F_AtcTcEMF(Kind, tp0)) / (tp1 - tp0);
        eT := F_AtcTcEMF(Kind, t);
        r := eT - e;
        ar := ABS(r);
        IF ar < rBest THEN
            rBest := ar;
            tBest := t;
            stall := 0;
        ELSE
            stall := stall + 1;
            IF stall >= 3 AND tHi - tLo < 1.0e-2 THEN
                // noise floor: residual bounces, bracket already tight
                EXIT;
            END_IF;
        END_IF;
        IF ar <= 1.0e-12 THEN
            EXIT;
        END_IF;
        IF r > 0.0 THEN
            tHi := t;
        ELSE
            tLo := t;
        END_IF;
        tn := t - r / se;
        IF (NOT (tn > tLo AND tn < tHi)) OR (se <= 0.0) THEN
            tn := 0.5 * (tLo + tHi);
        END_IF;
        IF ABS(tn - t) <= 1.0e-13 THEN
            tBest := tn;
            EXIT;
        END_IF;
        t := tn;
    END_WHILE;
    F_AtcTcTempExact := tBest;
END_FUNCTION


// F_AtcRtdR — RTD resistance in ohms for a temperature.
// PT100/PT500/PT1000: IEC 60751 Callendar-Van Dusen, -200..850 degC.
// Ni100/Ni1000: DIN 43760 nickel polynomial, -60..250 degC.
// Returns -1.0E+30 on out-of-range input.
FUNCTION F_AtcRtdR : LREAL
VAR_INPUT
    Kind : ST_AtcRtdType; // RTD_PT100=0, PT500=1, PT1000=2, NI100=3, NI1000=4
    TempC : LREAL;        // temperature degC — range depends on type
END_VAR
VAR
    r0 : LREAL;
    t : LREAL;
    t2 : LREAL;
    pt : BOOL;
    ok : BOOL;
END_VAR
    ok := TRUE;
    pt := FALSE;
    r0 := 0.0;
    IF Kind = RTD_PT100 THEN r0 := 100.0; pt := TRUE;
    ELSIF Kind = RTD_PT500 THEN r0 := 500.0; pt := TRUE;
    ELSIF Kind = RTD_PT1000 THEN r0 := 1000.0; pt := TRUE;
    ELSIF Kind = RTD_NI100 THEN r0 := 100.0;
    ELSIF Kind = RTD_NI1000 THEN r0 := 1000.0;
    ELSE ok := FALSE;
    END_IF;
    t := TempC;
    IF pt AND ok THEN
        IF t < -200.0 OR t > 850.0 THEN ok := FALSE; END_IF;
    ELSIF ok THEN
        IF t < -60.0 OR t > 250.0 THEN ok := FALSE; END_IF;
    END_IF;
    IF NOT ok THEN
        F_AtcRtdR := -1.0E30;
    ELSIF pt THEN
        t2 := t * t;
        IF t < 0.0 THEN
            // CVD with the t<0 C term: R0*(1 + A t + B t^2 + C (t-100) t^3)
            F_AtcRtdR := r0 * (1.0 + 3.9083e-3 * t - 5.7750e-7 * t2
                - 4.1830e-12 * (t - 100.0) * t2 * t);
        ELSE
            F_AtcRtdR := r0 * (1.0 + 3.9083e-3 * t - 5.7750e-7 * t2);
        END_IF;
    ELSE
        // DIN 43760 Ni: R0*(1 + A t + B t^2 + D t^4 + F t^6)
        t2 := t * t;
        F_AtcRtdR := r0 * (1.0 + 5.485e-3 * t + 6.650e-6 * t2
            + 2.805e-11 * t2 * t2 - 2.0e-17 * t2 * t2 * t2);
    END_IF;
END_FUNCTION

// F_AtcRtdT — RTD temperature in degC from measured resistance in ohms.
// PT*: quadratic CVD solve plus the UliEngineering 5th-degree
// sub-zero correction polynomial in resistance (peak residual
// < 6e-5 degC over -200..850). Ni*: 16-iteration Newton solve of the
// DIN 43760 polynomial. Returns -1.0E+30 when Resistance is outside
// the type's -200..850 (PT) or -60..250 (Ni) range.
FUNCTION F_AtcRtdT : LREAL
VAR_INPUT
    Kind : ST_AtcRtdType;    // RTD_PT100=0, PT500=1, PT1000=2, NI100=3, NI1000=4
    Resistance : LREAL;      // measured resistance in ohms
END_VAR
VAR
    r0 : LREAL;
    r : LREAL;
    rmin : LREAL;
    rmax : LREAL;
    disc : LREAL;
    t : LREAL;
    t2 : LREAL;
    f : LREAL;
    df : LREAL;
    s : LREAL;
    i : DINT;
    pt : BOOL;
    ok : BOOL;
    c : ARRAY[0..5] OF LREAL;
END_VAR
    ok := TRUE;
    pt := FALSE;
    r0 := 0.0;
    IF Kind = RTD_PT100 THEN r0 := 100.0; pt := TRUE;
    ELSIF Kind = RTD_PT500 THEN r0 := 500.0; pt := TRUE;
    ELSIF Kind = RTD_PT1000 THEN r0 := 1000.0; pt := TRUE;
    ELSIF Kind = RTD_NI100 THEN r0 := 100.0;
    ELSIF Kind = RTD_NI1000 THEN r0 := 1000.0;
    ELSE ok := FALSE;
    END_IF;
    r := Resistance;
    IF ok THEN
        IF pt THEN
            rmin := F_AtcRtdR(Kind, -200.0);
            rmax := F_AtcRtdR(Kind, 850.0);
        ELSE
            rmin := F_AtcRtdR(Kind, -60.0);
            rmax := F_AtcRtdR(Kind, 250.0);
        END_IF;
        IF r <= 0.0 OR r < rmin OR r > rmax THEN ok := FALSE; END_IF;
    END_IF;
    IF NOT ok THEN
        F_AtcRtdT := -1.0E30;
    ELSIF pt THEN
        // t = (-R0 A + sqrt(disc)) / (2 R0 B), B < 0
        disc := r0 * r0 * 3.9083e-3 * 3.9083e-3
            - 4.0 * r0 * (-5.7750e-7) * (r0 - r);
        t := (-r0 * 3.9083e-3 + F_AtcSqrt(disc))
            / (2.0 * r0 * (-5.7750e-7));
        IF r < r0 THEN
            // sub-zero C-term correction, poly in resistance (ascending)
            IF Kind = RTD_PT100 THEN
                c[0] := 4.84112370; c[1] := -1.61875985e-1;
                c[2] := 1.80282972e-3; c[3] := -5.34227299e-6;
                c[4] := -2.85842067e-8; c[5] := 1.51892983e-10;
            ELSIF Kind = RTD_PT500 THEN
                c[0] := 4.84112370; c[1] := -3.23751969e-2;
                c[2] := 7.21131888e-5; c[3] := -4.27381839e-8;
                c[4] := -4.57347308e-11; c[5] := 4.86057546e-14;
            ELSE
                c[0] := 4.84112370; c[1] := -1.61875985e-2;
                c[2] := 1.80282972e-5; c[3] := -5.34227299e-9;
                c[4] := -2.85842067e-12; c[5] := 1.51892983e-15;
            END_IF;
            s := c[5];
            FOR i := 4 TO 0 BY -1 DO
                s := s * r + c[i];
            END_FOR;
            t := t + s;
        END_IF;
        F_AtcRtdT := t;
    ELSE
        // Newton on R0*(1 + A t + B t^2 + D t^4 + F t^6) = r
        t := (r / r0 - 1.0) / 5.485e-3;
        FOR i := 1 TO 16 DO
            t2 := t * t;
            f := r0 * (1.0 + 5.485e-3 * t + 6.650e-6 * t2
                + 2.805e-11 * t2 * t2 - 2.0e-17 * t2 * t2 * t2) - r;
            df := r0 * (5.485e-3 + 2.0 * 6.650e-6 * t
                + 4.0 * 2.805e-11 * t * t2 - 12.0e-17 * t * t2 * t2);
            t := t - f / df;
        END_FOR;
        F_AtcRtdT := t;
    END_IF;
END_FUNCTION

// F_AtcNtcBetaT — NTC temperature in degC via the Beta-parameter
// model: 1/T = 1/T25 + ln(R/R25)/Beta, T in Kelvin, T25 = 298.15 K.
// R25 = resistance at 25 degC, Beta = material beta (e.g. 3435, 3950,
// 4400). Returns -1.0E+30 on invalid input.
FUNCTION F_AtcNtcBetaT : LREAL
VAR_INPUT
    Resistance : LREAL; // thermistor resistance in ohms (> 0)
    R25 : LREAL;        // thermistor resistance at 25 degC (> 0)
    Beta : LREAL;       // beta value (> 0)
END_VAR
VAR
    invt : LREAL;
END_VAR
    IF Resistance <= 0.0 OR R25 <= 0.0 OR Beta <= 0.0 THEN
        F_AtcNtcBetaT := -1.0E30;
    ELSE
        invt := 1.0 / 298.15 + F_AtcLn(Resistance / R25) / Beta;
        IF invt <= 0.0 THEN
            F_AtcNtcBetaT := -1.0E30;
        ELSE
            F_AtcNtcBetaT := 1.0 / invt - 273.15;
        END_IF;
    END_IF;
END_FUNCTION

// F_AtcNtcSHT — NTC temperature in degC via the Steinhart-Hart
// equation: 1/T = A + B ln R + C (ln R)^3, R in ohms, T in Kelvin.
// Coefficients come from a three-point calibration of the thermistor.
// Returns -1.0E+30 on invalid input.
FUNCTION F_AtcNtcSHT : LREAL
VAR_INPUT
    Resistance : LREAL; // thermistor resistance in ohms (> 0)
    A : LREAL;          // Steinhart-Hart coefficient A
    B : LREAL;          // Steinhart-Hart coefficient B
    C : LREAL;          // Steinhart-Hart coefficient C
END_VAR
VAR
    lnr : LREAL;
    invt : LREAL;
END_VAR
    IF Resistance <= 0.0 THEN
        F_AtcNtcSHT := -1.0E30;
    ELSE
        lnr := F_AtcLn(Resistance);
        invt := A + B * lnr + C * lnr * lnr * lnr;
        IF invt <= 0.0 THEN
            F_AtcNtcSHT := -1.0E30;
        ELSE
            F_AtcNtcSHT := 1.0 / invt - 273.15;
        END_IF;
    END_IF;
END_FUNCTION

// FB_AtcTcIn — thermocouple analog input: emf (mV) + cold-junction
// temperature -> degC. Optional PT1 filter on the emf (FiltT <= 0
// disables). Valid=FALSE when the compensated emf falls outside the
// type's ITS-90 table range; TempC then carries -1.0E+30.
FUNCTION_BLOCK FB_AtcTcIn
VAR_INPUT
    Execute : BOOL;      // run enable — processes only while TRUE
    Kind : ST_AtcTcType; // TC_B..TC_T (0..7)
    Emf : LREAL;         // measured emf in mV
    ColdJ : LREAL;       // cold/reference junction degC (0 = 0 degC ref)
    FiltT : LREAL;       // PT1 filter time constant on Emf (s); <=0 = off
    CycleTime : LREAL;   // scan period in seconds
    Reset : BOOL;        // TRUE clears filter state and restarts bumplessly
END_VAR
VAR_OUTPUT
    Done : BOOL;         // TRUE while the block ran this scan
    TempC : LREAL;       // junction temperature degC (-1.0E+30 when invalid)
    Valid : BOOL;        // FALSE when Kind/emf out of range
END_VAR
VAR
    ef : LREAL;
    have : BOOL;
END_VAR
    Done := FALSE;
    Valid := FALSE;
    IF Reset THEN
        ef := 0.0;
        have := FALSE;
    END_IF;
    IF Execute AND CycleTime > 0.0 THEN
        IF FiltT > 0.0 THEN
            IF NOT have THEN
                ef := Emf;
                have := TRUE;
            ELSE
                ef := ef + (Emf - ef) * (CycleTime / (FiltT + CycleTime));
            END_IF;
        ELSE
            ef := Emf;
        END_IF;
        TempC := F_AtcTcTemp(Kind, ef, ColdJ);
        Valid := TempC > -1.0E29;
        Done := TRUE;
    END_IF;
END_FUNCTION_BLOCK

// FB_AtcRtdIn — RTD analog input: resistance (ohm) -> degC.
// Optional 2-wire lead compensation: measured resistance minus
// 2*LeadR (per-conductor lead resistance; 0 for 3/4-wire hookups).
// Optional PT1 filter on the measured resistance. Valid=FALSE when
// the resistance is outside the type's range.
FUNCTION_BLOCK FB_AtcRtdIn
VAR_INPUT
    Execute : BOOL;       // run enable — processes only while TRUE
    Kind : ST_AtcRtdType; // RTD_PT100=0, PT500=1, PT1000=2, NI100=3, NI1000=4
    Resistance : LREAL;   // measured resistance in ohms
    LeadR : LREAL;        // lead resistance per conductor in ohms (2-wire)
    FiltT : LREAL;        // PT1 filter time constant on Resistance (s); <=0 = off
    CycleTime : LREAL;    // scan period in seconds
    Reset : BOOL;         // TRUE clears filter state and restarts bumplessly
END_VAR
VAR_OUTPUT
    Done : BOOL;          // TRUE while the block ran this scan
    TempC : LREAL;        // temperature degC (-1.0E+30 when invalid)
    Valid : BOOL;         // FALSE when Kind/resistance out of range
END_VAR
VAR
    rf : LREAL;
    have : BOOL;
END_VAR
    Done := FALSE;
    Valid := FALSE;
    IF Reset THEN
        rf := 0.0;
        have := FALSE;
    END_IF;
    IF Execute AND CycleTime > 0.0 THEN
        IF FiltT > 0.0 THEN
            IF NOT have THEN
                rf := Resistance;
                have := TRUE;
            ELSE
                rf := rf + (Resistance - rf) * (CycleTime / (FiltT + CycleTime));
            END_IF;
        ELSE
            rf := Resistance;
        END_IF;
        TempC := F_AtcRtdT(Kind, rf - 2.0 * LeadR);
        Valid := TempC > -1.0E29;
        Done := TRUE;
    END_IF;
END_FUNCTION_BLOCK

// FB_AtcNtcIn — NTC thermistor analog input: resistance (ohm) ->
// degC. Model selects the conversion:
//   NTC_BETA (0): Par1 = R25 (ohms at 25 degC), Par2 = Beta, Par3 unused
//   NTC_SH   (1): Par1 = A, Par2 = B, Par3 = C (Steinhart-Hart)
// Optional PT1 filter on the measured resistance. Valid=FALSE when
// the resistance is non-positive or the model parameters are invalid.
FUNCTION_BLOCK FB_AtcNtcIn
VAR_INPUT
    Execute : BOOL;         // run enable — processes only while TRUE
    Model : ST_AtcNtcModel; // NTC_BETA=0 or NTC_SH=1
    Resistance : LREAL;     // measured thermistor resistance in ohms
    Par1 : LREAL;           // Beta: R25;  SH: coefficient A
    Par2 : LREAL;           // Beta: Beta value; SH: coefficient B
    Par3 : LREAL;           // Beta: unused;  SH: coefficient C
    FiltT : LREAL;          // PT1 filter time constant on Resistance (s); <=0 = off
    CycleTime : LREAL;      // scan period in seconds
    Reset : BOOL;           // TRUE clears filter state and restarts bumplessly
END_VAR
VAR_OUTPUT
    Done : BOOL;            // TRUE while the block ran this scan
    TempC : LREAL;          // temperature degC (-1.0E+30 when invalid)
    Valid : BOOL;           // FALSE when resistance/parameters invalid
END_VAR
VAR
    rf : LREAL;
    have : BOOL;
END_VAR
    Done := FALSE;
    Valid := FALSE;
    IF Reset THEN
        rf := 0.0;
        have := FALSE;
    END_IF;
    IF Execute AND CycleTime > 0.0 THEN
        IF FiltT > 0.0 THEN
            IF NOT have THEN
                rf := Resistance;
                have := TRUE;
            ELSE
                rf := rf + (Resistance - rf) * (CycleTime / (FiltT + CycleTime));
            END_IF;
        ELSE
            rf := Resistance;
        END_IF;
        IF Model = NTC_BETA THEN
            TempC := F_AtcNtcBetaT(rf, Par1, Par2);
        ELSE
            TempC := F_AtcNtcSHT(rf, Par1, Par2, Par3);
        END_IF;
        Valid := TempC > -1.0E29;
        Done := TRUE;
    END_IF;
END_FUNCTION_BLOCK
