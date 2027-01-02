#!/usr/bin/env python3
"""aes70_device_fake.py — minimal AES70/OCA device fake for the
tplc-aes70 e2e.  Speaks real OCP.1 (Tether
tether/automation/aes70/Ocp.hpp): 10-byte sync frame
(0x3B + ver u16 + pduSize u32 + pduType u8 + msgCount u16)
carrying OCA messages.  Answers every command message
(pduType 0/1) with an OcaResponse (pduType 3) echoing
handle + paramCount + params, and answers KeepAlive (pduType 4)
with a KeepAlive frame — a real OSCP+OCP peer, not a stub."""
import socket, struct, sys, threading

PDU_CMD, PDU_CMDRRQ, PDU_NTF, PDU_RSP, PDU_KA = 0, 1, 2, 3, 4
SYNC = 0x3B
VER = 1


def recvn(s, n):
    b = b''
    while len(b) < n:
        c = s.recv(n - len(b))
        if not c:
            return None
        b += c
    return b


def read_frame(s):
    hdr = recvn(s, 10)
    if hdr is None or hdr[0] != SYNC:
        return None
    ver, psize = struct.unpack('>HI', hdr[1:7])
    ptype, mcount = hdr[7], struct.unpack('>H', hdr[8:10])[0]
    if ver != VER:
        return None
    body = recvn(s, psize) if psize else b''
    if body is None:
        return None
    return ptype, mcount, body


def send_frame(s, ptype, msgs):
    body = b''.join(msgs)
    hdr = (bytes([SYNC]) + struct.pack('>H', VER) +
           struct.pack('>I', len(body)) + bytes([ptype]) +
           struct.pack('>H', len(msgs)))
    s.sendall(hdr + body)


def parse_command(msg):
    """OcaCommand message: msgSize u32 | handle u32 | targetONo u32 |
    level u16 | index u16 | paramCount u8 | params.  Returns
    (handle, paramCount, params) or None."""
    if len(msg) < 4:
        return None
    msize = struct.unpack('>I', msg[:4])[0]
    if msize < 4 + 4 + 4 + 2 + 2 + 1 or msize > len(msg):
        return None
    handle = msg[4:8]
    pcount = msg[16]
    params = msg[17:msize]
    return handle, pcount, params


def build_response(handle, pcount, params):
    """OcaResponse message: msgSize u32 | handle u32 | status u8 |
    paramCount u8 | params.  msgSize includes itself."""
    body = handle + b'\x01' + bytes([pcount]) + params
    return struct.pack('>I', 4 + len(body)) + body


def handle(conn):
    try:
        while True:
            pkt = read_frame(conn)
            if pkt is None:
                break
            ptype, mcount, body = pkt
            if ptype == PDU_KA:
                # KeepAlive answer: pduType 4 + u32 heartbeat, no
                # messages (mirrors the codec's buildKeepaliveFrame)
                conn.sendall(bytes([SYNC]) + struct.pack('>H', VER) +
                             struct.pack('>I', 4) + bytes([PDU_KA]) +
                             struct.pack('>H', 0) + struct.pack('>I', 1))
                continue
            if ptype not in (PDU_CMD, PDU_CMDRRQ):
                continue
            resps = []
            off = 0
            for _ in range(mcount):
                if off + 4 > len(body):
                    break
                msize = struct.unpack('>I', body[off:off + 4])[0]
                if msize < 4 or off + msize > len(body):
                    break
                cmd = parse_command(body[off:off + msize])
                if cmd is not None:
                    handle_b, pcount, params = cmd
                    resps.append(build_response(handle_b, pcount,
                                                params))
                off += msize
            if resps:
                send_frame(conn, PDU_RSP, resps)
    except Exception:
        pass
    conn.close()


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 65000
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(('127.0.0.1', port))
    s.listen(4)
    print(f'aes70_device_fake on {port}', flush=True)
    while True:
        c, _ = s.accept()
        threading.Thread(target=handle, args=(c,), daemon=True).start()


if __name__ == '__main__':
    main()
