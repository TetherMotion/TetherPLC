#!/usr/bin/env python3
"""TLS variant of ha_ws_fake — same HA websocket contract over wss.
usage: ha_wss_fake.py <port> <frames-log> <cert> <key>
The plaintext fake is imported and its server socket is wrapped in
TLS; verification semantics stay entirely on the client side."""
import sys
import ssl
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import ha_ws_fake  # noqa: E402

if __name__ == "__main__":
    port = int(sys.argv[1])
    if len(sys.argv) > 2:
        ha_ws_fake.LOG = sys.argv[2]
    cert, key = sys.argv[3], sys.argv[4]
    srv = ha_ws_fake.Server(("127.0.0.1", port), ha_ws_fake.Handler)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(cert, key)
    srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
    print(f"ha_wss_fake on {port}", flush=True)
    srv.serve_forever()
