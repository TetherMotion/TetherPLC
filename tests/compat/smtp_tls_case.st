// smtp_tls_case.st — native FB_SmtpSend TLS modes through libcurl:
// STARTTLS + skip-verify must succeed, STARTTLS + full verification
// must fail against the self-signed peer, implicit TLS must succeed.
PROGRAM SmtpTlsCase
VAR
    mask      AT %QD0   : DINT;
    st        : INT;
    smtpStarttls     : FB_SmtpSend;
    smtpStarttlsFull : FB_SmtpSend;
    smtpImplicit     : FB_SmtpSend;
END_VAR

// case 1: STARTTLS required, peer verification skipped
smtpStarttls.HOST := '127.0.0.1';
smtpStarttls.PORT := 2526;
smtpStarttls.FROM := 'plc@home.local';
smtpStarttls.RCPT := 'ops@example.com';
smtpStarttls.SUBJECT := 'TLS Starttls';
smtpStarttls.BODY := 'starttls body';
smtpStarttls.TIMEOUT := T#10S;
smtpStarttls.TLS_MODE := 1;    // required STARTTLS
smtpStarttls.TLS_FLAGS := 1;   // skip peer verify (self-signed)
smtpStarttls.EXEC := st = 0;
smtpStarttls();

// case 2: STARTTLS required, FULL verification -> self-signed fails
smtpStarttlsFull.HOST := '127.0.0.1';
smtpStarttlsFull.PORT := 2526;
smtpStarttlsFull.FROM := 'plc@home.local';
smtpStarttlsFull.RCPT := 'ops@example.com';
smtpStarttlsFull.SUBJECT := 'TLS Verify Fail';
smtpStarttlsFull.BODY := 'must not arrive';
smtpStarttlsFull.TIMEOUT := T#10S;
smtpStarttlsFull.TLS_MODE := 1;
smtpStarttlsFull.TLS_FLAGS := 0;   // full verification
smtpStarttlsFull.EXEC := st = 1;
smtpStarttlsFull();

// case 3: implicit TLS (smtps) + skip verify
smtpImplicit.HOST := '127.0.0.1';
smtpImplicit.PORT := 2527;
smtpImplicit.FROM := 'plc@home.local';
smtpImplicit.RCPT := 'ops@example.com';
smtpImplicit.SUBJECT := 'TLS Implicit';
smtpImplicit.BODY := 'implicit body';
smtpImplicit.TIMEOUT := T#10S;
smtpImplicit.TLS_MODE := 2;    // implicit TLS
smtpImplicit.TLS_FLAGS := 1;   // skip peer verify
smtpImplicit.EXEC := st = 2;
smtpImplicit();

IF st = 0 AND smtpStarttls.DONE THEN
    IF smtpStarttls.STATUS = 1 AND smtpStarttls.RESP_CODE = 250 THEN
        mask := mask + 1;
    END_IF;
    st := 1;
ELSIF st = 1 AND smtpStarttlsFull.DONE THEN
    // certificate verification failure is a transport error
    IF smtpStarttlsFull.STATUS = 4 THEN
        mask := mask + 2;
    END_IF;
    st := 2;
ELSIF st = 2 AND smtpImplicit.DONE THEN
    IF smtpImplicit.STATUS = 1 AND smtpImplicit.RESP_CODE = 250 THEN
        mask := mask + 4;
    END_IF;
    st := 3;
END_IF;
END_PROGRAM
