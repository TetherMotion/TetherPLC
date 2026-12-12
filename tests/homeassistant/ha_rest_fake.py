#!/usr/bin/env python3
"""Minimal fake Home Assistant REST API for HA e2e tests.

Serves:
  GET  /api/states                 -> entity list (discovery)
  GET  /api/states/<entity_id>     -> one entity state
  POST /api/services/<domain>/<svc>-> 200 (command; body logged)
  POST /api/states/<entity_id>     -> 200 (state write; body logged)

Accepts `Authorization: Bearer test` or the JWT-shaped token used by
ha_api_case.st (any other token -> 401),
matching HA's long-lived-token contract closely enough to exercise
the client.  An optional second argument is a JSONL request log the
shell tests inspect for command/write payloads.
"""
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

STATES = [
    {
        "entity_id": "sensor.outdoor_temperature",
        "state": "21.5",
        "attributes": {
            "friendly_name": "Outdoor temperature",
            "unit_of_measurement": "degC",
            "device_class": "temperature",
            "min": -20,
            "max": 50,
            "step": 0.5,
        },
    },
    {
        "entity_id": "switch.circulation_pump",
        "state": "off",
        "attributes": {"friendly_name": "Circulation pump"},
    },
    {
        "entity_id": "climate.thermostat",
        "state": "heat",
        "attributes": {
            "friendly_name": "Thermostat",
            "temperature": 21.0,
            "current_temperature": 20.4,
            "hvac_modes": ["off", "heat", "auto"],
        },
    },
]

LOG = None


def log(rec):
    if not LOG:
        return
    with open(LOG, "a", encoding="utf-8") as f:
        f.write(json.dumps(rec, separators=(",", ":")) + "\n")


class H(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    TOKENS = {
        "Bearer test",
        # ha_api_case.st exercises a JWT-shaped long-lived token
        "Bearer eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJpc3MiOiJ0ZXN0LXBseSIsImlhdCI6MTcwMDAwMDAwMCwiZXhwIjoyMDAwMDAwMDAwfQ.sig_abcd1234-ABCD_xyz9876",
    }

    def _authed(self):
        if self.headers.get("Authorization") not in self.TOKENS:
            self.send_error(401)
            return False
        return True

    def _json(self, code, obj):
        body = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if not self._authed():
            return
        path = self.path.split("?")[0]
        log({"method": "GET", "path": path})
        if path == "/api/states":
            self._json(200, STATES)
            return
        if path.startswith("/api/states/"):
            ent = path[len("/api/states/"):]
            for s in STATES:
                if s["entity_id"] == ent:
                    self._json(200, s)
                    return
            self._json(404, {"message": "Entity not found."})
            return
        self.send_error(404)

    def do_POST(self):
        if not self._authed():
            return
        path = self.path.split("?")[0]
        n = int(self.headers.get("Content-Length", "0") or 0)
        if n == 0 and "chunked" in (self.headers.get("Transfer-Encoding") or "").lower():
            chunks = []
            while True:
                line = self.rfile.readline().strip()
                try:
                    size = int(line.split(b";")[0], 16)
                except ValueError:
                    break
                if size == 0:
                    self.rfile.readline()
                    break
                chunks.append(self.rfile.read(size))
                self.rfile.readline()
            raw = b"".join(chunks)
        else:
            raw = self.rfile.read(n) if n else b""
        try:
            body = json.loads(raw.decode() or "{}")
        except Exception:
            body = {"_raw": raw.decode(errors="replace")}
        log({"method": "POST", "path": path, "body": body})
        if path.startswith("/api/services/"):
            self._json(200, [])
            return
        if path.startswith("/api/states/"):
            self._json(200, {"entity_id": path[len("/api/states/"):]})
            return
        self.send_error(404)


class Srv(ThreadingHTTPServer):
    allow_reuse_address = True


def main():
    global LOG
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 11890
    if len(sys.argv) > 2:
        LOG = sys.argv[2]
        open(LOG, "w", encoding="utf-8").close()
    srv = Srv(("127.0.0.1", port), H)
    print(f"fake HA REST on {port}", flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
