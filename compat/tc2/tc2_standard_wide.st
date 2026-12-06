// Tc2_Standard wide-string functions (TwinCAT 3 PLC Library Tc2_Standard).
// W* signatures mirror IEC 61131-3 string functions; bodies delegate to the
// same builtins, which already accept WSTRING operands.
// Sources: docs/plc/plan/21-twincat-libraries.md §7.

FUNCTION WCONCAT : WSTRING
VAR_INPUT
    STR1 : WSTRING; // first string — result is STR1 followed by STR2
    STR2 : WSTRING; // string appended to STR1
END_VAR
    WCONCAT := CONCAT(STR1, STR2);
END_FUNCTION

FUNCTION WDELETE : WSTRING
VAR_INPUT
    STR1 : WSTRING; // string to delete characters from
    LEN : INT; // number of characters to delete
    POS : INT; // 1-based position where deletion starts
END_VAR
    WDELETE := DELETE(STR1, LEN, POS);
END_FUNCTION

FUNCTION WFIND : INT
VAR_INPUT
    STR1 : WSTRING; // string searched in
    STR2 : WSTRING; // string searched for — result is the 1-based position or 0
END_VAR
    WFIND := FIND(STR1, STR2);
END_FUNCTION

FUNCTION WINSERT : WSTRING
VAR_INPUT
    STR1 : WSTRING; // string inserted into
    STR2 : WSTRING; // string inserted
    POS : INT; // 1-based position after which STR2 is inserted
END_VAR
    WINSERT := INSERT(STR1, STR2, POS);
END_FUNCTION

FUNCTION WLEFT : WSTRING
VAR_INPUT
    STR : WSTRING; // source string
    SIZE : INT; // number of leftmost characters returned
END_VAR
    WLEFT := LEFT(STR, SIZE);
END_FUNCTION

FUNCTION WLEN : INT
VAR_INPUT
    STR : WSTRING; // string whose length in characters is returned
END_VAR
    WLEN := LEN(STR);
END_FUNCTION

FUNCTION WMID : WSTRING
VAR_INPUT
    STR : WSTRING; // source string
    LEN : INT; // number of characters returned
    POS : INT; // 1-based position the extract starts at
END_VAR
    WMID := MID(STR, LEN, POS);
END_FUNCTION

FUNCTION WREPLACE : WSTRING
VAR_INPUT
    STR1 : WSTRING; // string replaced in
    STR2 : WSTRING; // replacement string
    L    : INT;
    P    : INT;
END_VAR
    WREPLACE := REPLACE(STR1, STR2, L, P);
END_FUNCTION

FUNCTION WRIGHT : WSTRING
VAR_INPUT
    STR : WSTRING; // source string
    SIZE : INT; // number of rightmost characters returned
END_VAR
    WRIGHT := RIGHT(STR, SIZE);
END_FUNCTION
