PROGRAM Main
VAR
    tick AT %QX0.0 : BOOL;
    t : TIME;
END_VAR
t := t + T#50ms;
IF t >= T#1s THEN
    t := T#0ms;
    tick := NOT tick;
END_IF;
END_PROGRAM
