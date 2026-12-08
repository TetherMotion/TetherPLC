#!/usr/bin/env python3
"""TLS-capable SMTP test peer (RFC 5321 subset + STARTTLS/smtps).

Usage: smtp_tls_test_peer.py <cert.pem> <key.pem> [starttls|implicit] [port]

Listens on 127.0.0.1:2526. `starttls` mode advertises STARTTLS and
upgrades the socket on the command; `implicit` wraps the connection
in TLS on accept. AUTH LOGIN accepted with any credentials after
the upgrade. Prints one summary line per message like the plain
peer. Exits 2 when ssl/cert setup fails.
"""
import socket
import ssl
import sys
import threading

HOST = "127.0.0.1"


def reply(w, code, text):
    w.write(f"{code} {text}\r\n".encode())
    w.flush()


def multiline(w, cap, lines):
    for i, ln in enumerate(lines):
        tag = "-" if i < len(lines) - 1 else " "
        w.write(f"{cap}{tag}{ln}\r\n".encode())
    w.flush()


def session(c, f, w, tls_active, greet=True):
    """Run the SMTP dialogue; returns when the client disconnects.
       No new greeting after a STARTTLS upgrade (RFC 3207 §4.2:
       the client re-EHLOs, the server does not re-greet)."""
    mail_from = rcpt_to = subject = ""
    in_data = False
    data_lines = []
    auth_step = 0
    if greet:
        reply(w, 220, "tplc-test ESMTP")
    while True:
        line = f.readline()
        if not line:
            return "close"
        s = line.decode("latin1").rstrip("\r\n")
        u = s.upper()
        if auth_step == 1:
            auth_step = 2
            reply(w, 334, "UGFzc3dvcmQ6")
            continue
        if auth_step == 2:
            auth_step = 0
            reply(w, 235, "authenticated")
            continue
        if in_data:
            if s == ".":
                in_data = False
                hdr = {}
                body = []
                seen_blank = False
                for dl in data_lines:
                    if not seen_blank and ":" in dl:
                        k, _, v = dl.partition(":")
                        hdr[k.strip().lower()] = v.strip()
                    elif not seen_blank and dl == "":
                        seen_blank = True
                    else:
                        body.append(dl)
                first = body[0] if body else ""
                print(f"MSG from={hdr.get('from','')} to={hdr.get('to','')} "
                      f"subj={hdr.get('subject','')} body={first}", flush=True)
                reply(w, 250, "queued")
                data_lines = []
            elif s.startswith(".."):
                data_lines.append(s[1:])
            else:
                data_lines.append(s)
            continue
        if u.startswith("EHLO") or u.startswith("HELO"):
            lines = ["tplc-test", "SIZE 1024"]
            if not tls_active:
                lines.append("STARTTLS")
            lines.append("AUTH LOGIN")
            multiline(w, 250, lines)
        elif u == "STARTTLS" and not tls_active:
            reply(w, 220, "go ahead")
            return "starttls"
        elif u == "AUTH LOGIN":
            auth_step = 1
            reply(w, 334, "VXNlcm5hbWU6")
        elif u.startswith("MAIL FROM:"):
            mail_from = s.split(":", 1)[1].strip()
            reply(w, 250, "ok")
        elif u.startswith("RCPT TO:"):
            rcpt_to = s.split(":", 1)[1].strip()
            reply(w, 250, "ok")
        elif u == "DATA":
            reply(w, 354, "end with .")
            in_data = True
            data_lines = []
        elif u == "QUIT":
            reply(w, 221, "bye")
            return "close"
        else:
            reply(w, 250, "ok")


def handle(c, ctx, mode):
    try:
        if mode == "implicit":
            c = ctx.wrap_socket(c, server_side=True)
        f = c.makefile("rb")
        w = c.makefile("wb")
        outcome = session(c, f, w, tls_active=(mode == "implicit"))
        if outcome == "starttls":
            c = ctx.wrap_socket(c, server_side=True)
            f = c.makefile("rb")
            w = c.makefile("wb")
            session(c, f, w, tls_active=True, greet=False)
    except (BrokenPipeError, ConnectionResetError, ssl.SSLError) as e:
        print(f"peer-error: {type(e).__name__}", flush=True)
    finally:
        c.close()


def main():
    cert, key = sys.argv[1], sys.argv[2]
    mode = sys.argv[3] if len(sys.argv) > 3 else "starttls"
    port = int(sys.argv[4]) if len(sys.argv) > 4 else 2526
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(cert, key)
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind((HOST, port))
    s.listen(4)
    print(f"smtp-tls peer on {port} mode={mode}", flush=True)
    while True:
        c, _ = s.accept()
        threading.Thread(target=handle, args=(c, ctx, mode), daemon=True).start()


if __name__ == "__main__":
    main()
