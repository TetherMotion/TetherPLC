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


def rest_setup_mqtt(token, broker_host, broker_port):
    """mqtt integration via the REST config flow (POST
    /api/config/config_entries/flow).  The flow validates the broker
    connection inline, so mosquitto must be up already."""
    st, d = req("POST", f"{BASE}/api/config/config_entries/flow",
                data={"handler": "mqtt"}, token=token)
    flow_id = d.get("flow_id")
    if st != 200 or not flow_id:
        print(f"mqtt flow create failed: {st} {json.dumps(d)[:200]}",
              file=sys.stderr)
        return False
    payload = {
        "broker": broker_host,
        "port": broker_port,
        "protocol": "5",
        # the expandable advanced section is required by the flow;
        # booleans/selects inside must be present even when unused
        "other_settings": {"set_client_cert": False, "set_ca_cert": "off"},
    }
    st, d = req("POST", f"{BASE}/api/config/config_entries/flow/{flow_id}",
                data=payload, token=token)
    ok = d.get("type") == "create_entry" or (
        d.get("type") == "abort" and "already" in str(d.get("reason", "")))
    print(f"mqtt flow result: {d.get('type')} {d.get('reason','')}",
          file=sys.stderr)
    if not ok:
        print(f"  detail: {json.dumps(d)[:300]}", file=sys.stderr)
    return ok


if __name__ == "__main__":
    broker_host = sys.argv[2] if len(sys.argv) > 2 else "127.0.0.1"
    broker_port = int(sys.argv[3]) if len(sys.argv) > 3 else 1883
    tok = onboard()
    print(f"token ok (len {len(tok)})", file=sys.stderr)
    try:
        ok = rest_setup_mqtt(tok, broker_host, broker_port)
        print(f"mqtt configured: {ok}", file=sys.stderr)
    except Exception as e:
        print(f"mqtt setup error: {e}", file=sys.stderr)
    print(tok)
