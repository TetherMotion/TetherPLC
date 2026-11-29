#!/usr/bin/env python3
"""Minimal fake Home Assistant REST API for `tplc ha discover/add` e2e.

Serves GET /api/states with a couple of entities.  Requires
`Authorization: Bearer test` (any other token -> 401), matching HA's
long-lived-token contract closely enough to exercise the client.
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
        "state": "on",
        "attributes": {"friendly_name": "Circulation pump"},
    },
]


class H(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    def do_GET(self):
        if self.path.split("?")[0] != "/api/states":
            self.send_error(404)
            return
        if self.headers.get("Authorization") != "Bearer test":
            self.send_error(401)
            return
        body = json.dumps(STATES).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 11890
    srv = ThreadingHTTPServer(("127.0.0.1", port), H)
    print(f"fake HA REST on {port}", flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
