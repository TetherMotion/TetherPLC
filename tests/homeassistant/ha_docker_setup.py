#!/usr/bin/env python3
"""Provision a fresh dockerised Home Assistant for the e2e suite.

Steps (all unauthenticated onboarding + OAuth password flow):
  1. POST /api/onboarding/users      -> first user + auth code
  2. POST /auth/token                -> access/refresh tokens
  3. finish remaining onboarding steps
  4. websocket: mqtt config flow     -> broker integration entry
  5. print the access token (stdout, last line) for the shell driver

Idempotent-ish: when onboarding is already complete, falls back to the
password grant with the same well-known credentials.
"""
import json
import sys
import time
import urllib.request
import urllib.parse

BASE = sys.argv[1] if len(sys.argv) > 1 else "http://127.0.0.1:8123"
USER = "e2e"
PASSWORD = "e2e-test-pass"
CLIENT_ID = f"{BASE}/"


def req(method, url, data=None, token=None, form=False, timeout=10):
    body = None
    headers = {}
    if data is not None:
        if form:
            body = urllib.parse.urlencode(data).encode()
            headers["Content-Type"] = "application/x-www-form-urlencoded"
        else:
            body = json.dumps(data).encode()
            headers["Content-Type"] = "application/json"
    if token:
        headers["Authorization"] = f"Bearer {token}"
    r = urllib.request.Request(url, data=body, method=method, headers=headers)
    try:
        with urllib.request.urlopen(r, timeout=timeout) as resp:
            raw = resp.read()
            return resp.status, json.loads(raw) if raw else {}
    except urllib.error.HTTPError as e:
        raw = e.read()
        try:
            return e.code, json.loads(raw)
        except Exception:
            return e.code, {"raw": raw.decode(errors="replace")[:200]}


def wait_up(deadline=180):
    end = time.time() + deadline
    while time.time() < end:
        try:
            with urllib.request.urlopen(f"{BASE}/api/onboarding", timeout=3) as resp:
                return json.loads(resp.read())
        except Exception:
            time.sleep(3)
    raise SystemExit("HA did not come up")


def onboard():
    raw = wait_up()
    steps = {st["step"]: st["done"] for st in raw} if isinstance(raw, list) else raw
    token = None
    if steps.get("user", True):
        # user step already done -> password grant
        st, tok = req("POST", f"{BASE}/auth/token", form=True, data={
            "grant_type": "password",
            "username": USER,
            "password": PASSWORD,
            "client_id": CLIENT_ID,
        })
        if st == 200 and "access_token" in tok:
            return tok["access_token"]
        raise SystemExit(f"password grant failed: {st} {tok}")

    # create the first user
    st, user = req("POST", f"{BASE}/api/onboarding/users", data={
        "client_id": CLIENT_ID,
        "name": "E2E",
        "username": USER,
        "password": PASSWORD,
        "language": "en",
    })
    if st != 200 or "auth_code" not in user:
        raise SystemExit(f"onboarding user failed: {st} {user}")
    st, tok = req("POST", f"{BASE}/auth/token", form=True, data={
        "grant_type": "authorization_code",
        "code": user["auth_code"],
        "client_id": CLIENT_ID,
    })
    if st != 200:
        raise SystemExit(f"code exchange failed: {st} {tok}")
    token = tok["access_token"]

    # finish the remaining onboarding steps (best effort)
    for step in ("core_config", "analytics", "integration"):
        if not steps.get(step, False):
            req("POST", f"{BASE}/api/onboarding/{step}",
                data={"client_id": CLIENT_ID}, token=token)
    return token


def ws_setup_mqtt(token, broker_host, broker_port):
    """minimal websocket client: auth + mqtt config flow"""
    import socket
    import base64
    import os

    host = BASE.split("://", 1)[1].split("/")[0]
    h, _, pt = host.partition(":")
    port = int(pt or 8123)
    s = socket.create_connection((h, port), timeout=15)
    key = base64.b64encode(os.urandom(16)).decode()
    upgrade = (
        f"GET /api/websocket HTTP/1.1\r\nHost: {host}\r\n"
        "Upgrade: websocket\r\nConnection: Upgrade\r\n"
        f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n"
    )
    s.sendall(upgrade.encode())
    buf = b""
    while b"\r\n\r\n" not in buf:
        buf += s.recv(2048)
    assert b"101" in buf.split(b"\r\n", 1)[0], buf[:200]
    rest = buf.split(b"\r\n\r\n", 1)[1]
    stream = bytearray(rest)

    mid = [0]

    def enc(payload: bytes) -> bytes:
        # client frames must be masked
        mask = b"\x01\x02\x03\x04"
        ln = len(payload)
        if ln < 126:
            hdr = bytes([0x81, 0x80 | ln])
        elif ln < 65536:
            hdr = bytes([0x81, 0x80 | 126]) + ln.to_bytes(2, "big")
        else:
            hdr = bytes([0x81, 0x80 | 127]) + ln.to_bytes(8, "big")
        masked = bytes(c ^ mask[i % 4] for i, c in enumerate(payload))
        return hdr + mask + masked

    def send(obj):
        if obj.get("type") != "auth":
            mid[0] += 1
            obj.setdefault("id", mid[0])
        s.sendall(enc(json.dumps(obj).encode()))
        return obj.get("id", 0)

    def recv_msg():
        while True:
            # fill until at least one full frame
            while len(stream) < 2:
                chunk = s.recv(4096)
                if not chunk:
                    raise SystemExit("ws closed")
                stream.extend(chunk)
            b1 = stream[1]
            ln = b1 & 0x7F
            off = 2
            if ln == 126:
                while len(stream) < 4:
                    stream.extend(s.recv(4096))
                ln = int.from_bytes(stream[2:4], "big")
                off = 4
            elif ln == 127:
                while len(stream) < 10:
                    stream.extend(s.recv(4096))
                ln = int.from_bytes(stream[2:10], "big")
                off = 10
            while len(stream) < off + ln:
                chunk = s.recv(4096)
                if not chunk:
                    raise SystemExit("ws closed")
                stream.extend(chunk)
            payload = bytes(stream[off:off + ln])
            del stream[:off + ln]
            opcode = None
            try:
                return json.loads(payload.decode())
            except Exception:
                continue

    # auth phase
    m = recv_msg()
    assert m.get("type") == "auth_required", m
    send({"type": "auth", "access_token": token})
    m = recv_msg()
    if m.get("type") != "auth_ok":
        raise SystemExit(f"ws auth failed: {m}")

    # mqtt config flow
    fid = send({"type": "config_entries/flow/create", "handler": "mqtt"})
    while True:
        m = recv_msg()
        if m.get("id") == fid:
            break
    res = m.get("result", {})
    print(f"mqtt flow create full: {json.dumps(res)[:400]}", file=sys.stderr)
    flow_id = res.get("flow_id")
    if not flow_id:
        print(f"mqtt flow create: {m}", file=sys.stderr)
        return False
    cid = send({
        "type": "config_entries/flow/configure",
        "flow_id": flow_id,
        "user_input": {"broker": broker_host, "port": broker_port},
    })
    while True:
        m = recv_msg()
        if m.get("id") == cid:
            break
    res = m.get("result", {})
    print(f"mqtt flow configure full: {json.dumps(res)[:400]}", file=sys.stderr)
    ok = res.get("type") in ("create_entry", "abort")
    print(f"mqtt flow result: {res.get('type')} {res.get('reason','')}",
          file=sys.stderr)
    s.close()
    return ok


if __name__ == "__main__":
    broker_host = sys.argv[2] if len(sys.argv) > 2 else "127.0.0.1"
    broker_port = int(sys.argv[3]) if len(sys.argv) > 3 else 1883
    tok = onboard()
    print(f"token ok (len {len(tok)})", file=sys.stderr)
    try:
        ok = ws_setup_mqtt(tok, broker_host, broker_port)
        print(f"mqtt configured: {ok}", file=sys.stderr)
    except Exception as e:
        print(f"mqtt setup error: {e}", file=sys.stderr)
    print(tok)
