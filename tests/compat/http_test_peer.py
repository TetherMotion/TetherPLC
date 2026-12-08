#!/usr/bin/env python3
"""HTTP test peer for netd validation: GET/POST echo, 404, chunked."""
import json
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

class H(BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def _body(self):
        out = b""
        te = self.headers.get("Transfer-Encoding", "")
        if "chunked" in te:
            while True:
                line = self.rfile.readline().strip()
                n = int(line, 16)
                if n == 0:
                    self.rfile.readline()
                    break
                out += self.rfile.read(n)
                self.rfile.readline()
            return out
        cl = int(self.headers.get("Content-Length", 0) or 0)
        return self.rfile.read(cl) if cl else b""
    def do_GET(self):
        if self.path == "/missing":
            self.send_response(404); self.end_headers()
            self.wfile.write(b"not here")
            return
        if self.path == "/big":
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.end_headers()
            self.wfile.write(bytes(range(256)) * 200)  # 51200 bytes
            return
        body = json.dumps({"path": self.path, "ok": True}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.end_headers()
        self.wfile.write(body)
    def do_POST(self):
        data = self._body()
        body = json.dumps({"echo": data.decode(errors="replace"),
                           "len": len(data),
                           "auth": self.headers.get("Authorization", ""),
                           "xtest": self.headers.get("X-Test", "")}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.end_headers()
        self.wfile.write(body)

if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8180
    ThreadingHTTPServer(("127.0.0.1", port), H).serve_forever()
