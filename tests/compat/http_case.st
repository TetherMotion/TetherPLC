// http_case.st — FB_HttpRequest over the tplc-http service/netd:
// GET json, POST with body+custom headers, 404 fail, dead-port
// error. Each stage must reach its terminal status with the
// expected HTTP code.
PROGRAM HttpCase
VAR
    mask      AT %QD0   : DINT;
    st        : INT;
    get1      : FB_HttpRequest;
    post1     : FB_HttpRequest;
    miss1     : FB_HttpRequest;
    dead1     : FB_HttpRequest;
END_VAR

get1.VERB := 'GET';
get1.URL := 'http://127.0.0.1:8180/hello';
get1.HDRS := '';
get1.BODY := '';
get1.TIMEOUT := T#30S;
get1.EXEC := st = 0;
get1();

post1.VERB := 'POST';
post1.URL := 'http://127.0.0.1:8180/api/test';
post1.HDRS := 'Authorization: Bearer tok123$R$NContent-Type: application/json';
post1.BODY := '{"state":"42"}';
post1.TIMEOUT := T#30S;
post1.EXEC := st = 1;
post1();

miss1.VERB := 'GET';
miss1.URL := 'http://127.0.0.1:8180/missing';
miss1.TIMEOUT := T#30S;
miss1.EXEC := st = 2;
miss1();

dead1.VERB := 'GET';
dead1.URL := 'http://127.0.0.1:8199/dead';
dead1.TIMEOUT := T#3S;
dead1.EXEC := st = 3;
dead1();

IF st = 0 AND get1.DONE THEN
    IF get1.STATUS = 1 AND get1.HTTP_CODE = 200 THEN
        mask := mask + 1;
    END_IF;
    st := 1;
ELSIF st = 1 AND post1.DONE THEN
    IF post1.STATUS = 1 AND post1.HTTP_CODE = 200 THEN
        mask := mask + 2;
    END_IF;
    st := 2;
ELSIF st = 2 AND miss1.DONE THEN
    IF miss1.STATUS = 2 AND miss1.HTTP_CODE = 404 THEN
        mask := mask + 4;
    END_IF;
    st := 3;
ELSIF st = 3 AND dead1.DONE THEN
    IF dead1.STATUS = 4 OR dead1.STATUS = 3 THEN
        mask := mask + 8;
    END_IF;
    st := 4;
END_IF;
END_PROGRAM
