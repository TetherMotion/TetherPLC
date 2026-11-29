#!/usr/bin/env python3
"""Fake Home Assistant WebSocket API for OP5 e2e tests.

Speaks just enough RFC6455 + HA websocket contract:
  -> GET /api/websocket upgrade            (101)
  <- {"type":"auth_required"}
  -> {"type":"auth","access_token":...}    (must be "test")
  <- {"type":"auth_ok"}
  -> {"type":"subscribe_events",...}
  <- {"type":"result","success":true}
  <- state_changed events pushed on a timer / trigger file

Events pushed (one every 200ms, cycling):
  sensor.outdoor_temperature 22.5 / 23.5 / off-scan values.
A JSONL log of frames received is written for the shell assertions.
"""
import base64
import hashlib
import json
import socketserver
import struct
import sys
import threading
import time

LOG = None
PUSH_ENTITY = "sensor.outdoor_temperature"
PUSH_VALUES = ["22.5", "23.5", "21.0"]


def log(rec):
    if not LOG:
        return
    with open(LOG, "a", encoding="utf-8") as f:
        f.write(json.dumps(rec, separators=(",", ":")) + "\n")


def frame_encode(payload: bytes, opcode: int = 1) -> bytes:
    b0 = 0x80 | opcode
    ln = len(payload)
    if ln < 126:
        hdr = struct.pack("!BB", b0, ln)
    elif ln < 65536:
        hdr = struct.pack("!BBH", b0, 126, ln)
    else:
        hdr = struct.pack("!BBQ", b0, 127, ln)
    return hdr + payload


def frame_decode(buf: bytearray):
    """pop one frame from buf; returns (opcode, payload) or None"""
    if len(buf) < 2:
        return None
    b0, b1 = buf[0], buf[1]
    opcode = b0 & 0x0F
    masked = b1 & 0x80
    ln = b1 & 0x7F
    off = 2
    if ln == 126:
        if len(buf) < 4:
            return None
        ln = struct.unpack("!H", buf[2:4])[0]
        off = 4
    elif ln == 127:
        if len(buf) < 10:
            return None
        ln = struct.unpack("!Q", buf[2:10])[0]
        off = 10
    mask = b""
    if masked:
        if len(buf) < off + 4:
            return None
        mask = bytes(buf[off:off + 4])
        off += 4
    if len(buf) < off + ln:
        return None
    payload = bytes(buf[off:off + ln])
    if masked:
        payload = bytes(c ^ mask[i % 4] for i, c in enumerate(payload))
    del buf[:off + ln]
    return opcode, payload


class Handler(socketserver.BaseRequestHandler):
    def handle(self):
        # --- HTTP upgrade ---
        data = b""
        while b"\r\n\r\n" not in data:
            chunk = self.request.recv(1024)
            if not chunk:
                return
            data += chunk
        head, rest = data.split(b"\r\n\r\n", 1)
        log({"http": head.decode(errors="replace").splitlines()[0]})
        key = ""
        for line in head.decode(errors="replace").splitlines():
            if line.lower().startswith("sec-websocket-key:"):
                key = line.split(":", 1)[1].strip()
        accept = base64.b64encode(
            hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()
        ).decode()
        self.request.sendall(
            ("HTTP/1.1 101 Switching Protocols\r\n"
             "Upgrade: websocket\r\nConnection: Upgrade\r\n"
             f"Sec-WebSocket-Accept: {accept}\r\n\r\n").encode()
        )
        buf = bytearray(rest)
        self.request.sendall(frame_encode(b'{"type":"auth_required","ha_version":"test"}'))

        authed = False
        subscribed = False
        pusher = None
        deadline = time.time() + 30
        while time.time() < deadline:
            try:
                self.request.settimeout(2.0)
                chunk = self.request.recv(2048)
                if chunk:
                    buf.extend(chunk)
                elif chunk == b"":
                    return
            except Exception:
                chunk = b""
            while True:
                fr = frame_decode(buf)
                if fr is None:
                    break
                opcode, payload = fr
                if opcode == 8:
                    return
                if opcode == 9:  # ping -> pong
                    self.request.sendall(frame_encode(payload, opcode=10))
                    continue
                if opcode != 1:
                    continue
                try:
                    msg = json.loads(payload.decode())
                except Exception:
                    continue
                log({"ws": msg})
                if msg.get("type") == "auth":
                    if msg.get("access_token") == "test":
                        authed = True
                        self.request.sendall(frame_encode(b'{"type":"auth_ok","ha_version":"test"}'))
                    else:
                        self.request.sendall(frame_encode(
                            b'{"type":"auth_invalid","message":"bad token"}'))
                        return
                elif msg.get("type") == "subscribe_events" and authed:
                    mid = msg.get("id", 1)
                    self.request.sendall(frame_encode(json.dumps(
                        {"id": mid, "type": "result", "success": True, "result": None}
                    ).encode()))
                    if not subscribed:
                        subscribed = True
                        pusher = threading.Thread(target=self._push, daemon=True)
                        pusher.start()
        return

    def _push(self):
        i = 0
        while True:
            time.sleep(0.2)
            val = PUSH_VALUES[i % len(PUSH_VALUES)]
            i += 1
            ev = {
                "id": 1,
                "type": "event",
                "event": {
                    "event_type": "state_changed",
                    "data": {
                        "entity_id": PUSH_ENTITY,
                        "old_state": {"entity_id": PUSH_ENTITY, "state": "0"},
                        "new_state": {
                            "entity_id": PUSH_ENTITY,
                            "state": val,
                            "attributes": {"unit_of_measurement": "degC"},
                        },
                    },
                },
            }
            try:
                self.request.sendall(frame_encode(json.dumps(ev).encode()))
            except Exception:
                return


class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True


if __name__ == "__main__":
    port = int(sys.argv[1])
    if len(sys.argv) > 2:
        LOG = sys.argv[2]
    srv = Server(("127.0.0.1", port), Handler)
    print(f"ha_ws_fake on {port}", flush=True)
    srv.serve_forever()
