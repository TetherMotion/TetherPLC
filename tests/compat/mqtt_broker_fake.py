#!/usr/bin/env python3
"""mqtt_broker_fake.py — minimal MQTT 3.1.1 broker for the
tplc-mqtt e2e.  Answers CONNECT->CONNACK (parsing and storing any
last-will), SUBSCRIBE->SUBACK, broadcasts PUBLISH to every
subscriber across connections, stores retained publishes, and
publishes a connection's will when it closes WITHOUT a DISCONNECT
(ungraceful drop).  UNSUBSCRIBE->UNSUBACK, PINGREQ->PINGRESP.
Not a real broker — just enough for the client e2e."""
import socket, ssl, struct, sys, threading, time
import base64, hashlib

SUBS = {}       # conn -> {topic filter: granted qos} (all connections)
RETAINED = {}   # topic -> payload
LOCK = threading.Lock()
MSGID = [1]     # broker->client packet ids for qos>0 publishes
CONNS = set()   # live client sockets
SRV = [None]    # listener socket
TLSCTX = [None] # ssl context when --tls
BOUNCE = [None] # {'topic','delay'} one-shot self-bounce
RESPONDER = [None]  # topic that triggers a req/resp reply
INJECT = []         # [{'topic','payload','delay','period','next'}]
WS_MODE = [False]   # --ws: HTTP upgrade then RFC6455 framing
LOGPUB = [False]  # --logpub: print every client publish as 'PUB <topic> <payload>'

WS_GUID = '258EAFA5-E914-47DA-95CA-C5AB0DC85B11'

class WsSock:
    """minimal RFC6455 server-side wrapper around a connected
    socket: recv() yields application bytes reassembled from
    (masked) client frames — continuation frames are joined — and
    sendall() wraps each payload in one unmasked binary frame.
    Exposes the socket methods handle() uses."""
    def __init__(self, sock):
        self._s = sock
        self._buf = bytearray()
        self._frag = bytearray()
        self._eof = False

    def settimeout(self, t): return self._s.settimeout(t)
    def fileno(self): return self._s.fileno()
    def close(self):
        try: self._s.close()
        except Exception: pass
    def shutdown(self, h):
        try: return self._s.shutdown(h)
        except Exception: return None

    def recv(self, n):
        while len(self._buf) < n and not self._eof:
            if not self._fill():
                break
        out = bytes(self._buf[:n]); del self._buf[:n]
        return out

    def sendall(self, data):
        ln = len(data)
        if ln < 126:
            hdr = bytes([0x82, ln])
        elif ln < 65536:
            hdr = bytes([0x82, 126]) + struct.pack('>H', ln)
        else:
            hdr = bytes([0x82, 127]) + struct.pack('>Q', ln)
        self._s.sendall(hdr + bytes(data))

    def _pong(self, payload):
        ln = len(payload)
        hdr = bytes([0x8A, ln]) if ln < 126 else \
            bytes([0x8A, 126]) + struct.pack('>H', ln)
        self._s.sendall(hdr + payload)

    def _fill(self):
        """read WS frames until application data lands in _buf;
        control frames (ping/close/pong) handled inline."""
        while True:
            h = self._s.recv(2)
            if len(h) < 2:
                self._eof = True
                return False
            b0, b1 = h[0], h[1]
            fin = b0 & 0x80
            op = b0 & 0x0F
            ln = b1 & 0x7F
            if ln == 126:
                e = self._s.recv(2)
                if len(e) < 2:
                    self._eof = True; return False
                ln = struct.unpack('>H', e)[0]
            elif ln == 127:
                e = self._s.recv(8)
                if len(e) < 8:
                    self._eof = True; return False
                ln = struct.unpack('>Q', e)[0]
            key = b''
            if b1 & 0x80:
                key = self._s.recv(4)
                if len(key) < 4:
                    self._eof = True; return False
            payload = b''
            while len(payload) < ln:
                c = self._s.recv(ln - len(payload))
                if not c:
                    self._eof = True; return False
                payload += c
            if key:
                payload = bytes(b ^ key[i & 3]
                                for i, b in enumerate(payload))
            if op == 0x8:                       # close
                self._eof = True
                return False
            if op == 0x9:                       # ping -> pong
                self._pong(payload)
                continue
            if op == 0xA:                       # pong — ignore
                continue
            self._frag += payload               # data frame(s)
            if fin:
                self._buf += self._frag
                self._frag.clear()
                return True

def ws_handshake(s):
    """RFC6455 server handshake: read the HTTP upgrade request,
    answer 101, return a WsSock for the frame phase."""
    req = b''
    while b'\r\n\r\n' not in req:
        c = s.recv(1)
        if not c:
            raise ConnectionError('eof in ws handshake')
        req += c
        if len(req) > 8192:
            raise ConnectionError('ws headers too large')
    key = None
    for line in req.decode('latin1').split('\r\n'):
        if line.lower().startswith('sec-websocket-key:'):
            key = line.split(':', 1)[1].strip()
    if not key:
        raise ConnectionError('ws handshake: no Sec-WebSocket-Key')
    accept = base64.b64encode(
        hashlib.sha1((key + WS_GUID).encode()).digest()).decode()
    s.sendall(('HTTP/1.1 101 Switching Protocols\r\n'
               'Upgrade: websocket\r\n'
               'Connection: Upgrade\r\n'
               'Sec-WebSocket-Accept: ' + accept + '\r\n\r\n'
               ).encode())
    return WsSock(s)

def read_varint(s):
    mult, val = 1, 0
    for _ in range(4):
        b = s.recv(1)
        if not b: return None
        val += (b[0] & 0x7F) * mult
        if not (b[0] & 0x80): return val
        mult *= 128
    return val

def read_packet(s):
    h = s.recv(1)
    if not h: return None, None
    rl = read_varint(s)
    if rl is None: return None, None
    body = b''
    while len(body) < rl:
        c = s.recv(rl - len(body))
        if not c: return None, None
        body += c
    return h[0], body

def send(s, hdr, body):
    rl = len(body); enc = b''
    while True:
        d = rl % 128; rl //= 128
        enc += bytes([d | (0x80 if rl else 0)])
        if not rl: break
    s.sendall(bytes([hdr]) + enc + body)

def topic_match(flt, topic):
    """minimal filter match: exact, '#'-suffix prefix, or '#' alone"""
    if flt == topic or flt == '#':
        return True
    if flt.endswith('/#') and topic.startswith(flt[:-1]):
        return True
    return False

VERSIONS = {}    # conn -> protocol level (4 = 3.1.1, 5 = 5.0)

def publish_to(topic, payload, qos=0, props_raw=b'\x00'):
    """broadcast a PUBLISH to every matching subscriber at
    min(pub qos, granted qos); qos>0 carries a packet id.
    v5 subscribers get the publisher's property block
    (props_raw, default empty)."""
    with LOCK:
        targets = [(c, fs, VERSIONS.get(c, 4)) for c, fs in SUBS.items()]
        mid = MSGID[0]; MSGID[0] += 1
    for conn, fs, ver in targets:
        for f, gq in fs.items():
            if topic_match(f, topic):
                eff = min(qos, gq)
                body = struct.pack('>H', len(topic)) + topic.encode()
                if eff:
                    body += struct.pack('>H', mid)
                if ver == 5:
                    body += props_raw
                body += payload
                try:
                    send(conn, 0x30 | (eff << 1), body)
                except Exception:
                    pass
                break

def skip_props(body, pos):
    """MQTT5: properties = varint length + bytes; return pos after"""
    plen, p = 0, pos
    mult = 1
    while p < len(body):
        b = body[p]; p += 1
        plen += (b & 0x7F) * mult
        if not (b & 0x80):
            break
        mult *= 128
    return p + plen

def parse_will(body):
    """extract last-will + protocol version from a CONNECT body
    (MQTT 3.1.1 and 5.0)"""
    try:
        plen = struct.unpack('>H', body[0:2])[0]
        pos = 2 + plen                     # protocol name
        level = body[pos]
        flags = body[pos + 1]              # connect flags
        pos += 4                           # level+flags+keepalive
        if level == 5:
            pos = skip_props(body, pos)    # connect properties
        cid_len = struct.unpack('>H', body[pos:pos+2])[0]
        pos += 2
        client_id = body[pos:pos+cid_len].decode(errors='replace')
        pos += cid_len
        will = None
        if flags & 0x04:
            if level == 5:
                pos = skip_props(body, pos)    # will properties
            wt_len = struct.unpack('>H', body[pos:pos+2])[0]
            pos += 2
            will_topic = body[pos:pos+wt_len].decode()
            pos += wt_len
            wm_len = struct.unpack('>H', body[pos:pos+2])[0]
            pos += 2
            will_msg = body[pos:pos+wm_len]
            pos += wm_len
            will = {'topic': will_topic, 'payload': will_msg,
                    'qos': (flags >> 3) & 3,
                    'retain': (flags >> 5) & 1}
        user = pw = ''
        if flags & 0x80:
            ul = struct.unpack('>H', body[pos:pos+2])[0]
            pos += 2
            user = body[pos:pos+ul].decode(errors='replace')
            pos += ul
        if flags & 0x40:
            pl = struct.unpack('>H', body[pos:pos+2])[0]
            pos += 2
            pw = body[pos:pos+pl].decode(errors='replace')
            pos += pl
        out = {'will': will, 'version': level,
               'client_id': client_id, 'user': user, 'pass': pw}
        if user or pw or client_id:
            # never log the password value — only that one was sent
            print('CONNECT cid=%r user=%r has_pass=%s' %
                  (client_id, user, bool(pw)), flush=True)
        return out
    except Exception:
        return {'will': None, 'version': 4}

def parse_publish_props(body, pos):
    """parse MQTT5 PUBLISH properties at body[pos]; returns
    (props_dict, payload_start).  Only the fields the e2e checks
    are decoded; unknown ids stop the walk."""
    # properties = varint length + bytes
    q = pos
    plen = 0
    mult = 1
    while q < len(body):
        b = body[q]; q += 1
        plen += (b & 0x7F) * mult
        if not (b & 0x80):
            break
        mult *= 128
    p = q
    end = p + plen
    props = {}
    def take(n):
        nonlocal p
        v = body[p:p+n]; p += n; return v
    def u16(): return struct.unpack('>H', take(2))[0]
    def u32(): return struct.unpack('>I', take(4))[0]
    def u8(): return take(1)[0]
    def s():
        n = u16(); return take(n).decode('utf-8', 'replace')
    while p < end:
        pid = u8()
        if pid == 0x01: props['fmt'] = u8()
        elif pid == 0x02: props['expiry'] = u32()
        elif pid == 0x03: props['ctype'] = s()
        elif pid == 0x08: props['rtopic'] = s()
        elif pid == 0x09:
            n = u16(); props['corr'] = take(n).hex()
        elif pid == 0x26:
            k = s(); v = s()
            props.setdefault('uprops', []).append(f'{k}={v}')
        else:
            break
    return props, end

def handle(conn):
    will = None
    clean = False
    v5 = False
    try:
        while True:
            hdr, body = read_packet(conn)
            if hdr is None: break
            ptype = hdr >> 4
            if ptype == 1:      # CONNECT -> CONNACK (session 0, rc 0)
                parsed = parse_will(body)
                will = parsed['will']
                if will is not None:
                    print('WILL topic=%r payload=%r retain=%s qos=%s' %
                          (will['topic'], will['payload'],
                           will['retain'], will['qos']), flush=True)
                v5 = parsed['version'] == 5
                VERSIONS[conn] = parsed['version']
                if v5:
                    # CONNACK v5: ack flags + reason + properties
                    send(conn, 0x20, b'\x00\x00\x00')
                else:
                    send(conn, 0x20, b'\x00\x00')
            elif ptype == 8:    # SUBSCRIBE -> SUBACK + retained delivery
                # body: packet id + [v5 props] + repeated
                # (topic len, topic, opts, [v5 props])
                sprows = []
                if v5:
                    # v5 inserts a properties field after the packet id
                    pos = skip_props(body, 2)
                    # capture the props block for logging
                    q = 2; plen = 0; mult = 1
                    while q < len(body):
                        b = body[q]; q += 1
                        plen += (b & 0x7F) * mult
                        if not (b & 0x80):
                            break
                        mult *= 128
                    pe = q + plen
                    pp = q
                    while pp < pe:
                        pid = body[pp]; pp += 1
                        if pid == 0x0B:   # subscription identifier (varint)
                            sid = 0; mv = 1
                            while pp < pe:
                                b = body[pp]; pp += 1
                                sid += (b & 0x7F) * mv
                                if not (b & 0x80):
                                    break
                                mv *= 128
                            sprows.append(f'sid={sid}')
                        elif pid == 0x26:  # user property
                            kl = struct.unpack('>H', body[pp:pp+2])[0]; pp += 2
                            k = body[pp:pp+kl].decode(); pp += kl
                            vl = struct.unpack('>H', body[pp:pp+2])[0]; pp += 2
                            v = body[pp:pp+vl].decode(); pp += vl
                            sprows.append(f'up={k}={v}')
                        elif pid in (0x01, 0x11, 0x13, 0x21, 0x22, 0x23,
                                     0x24, 0x25, 0x27, 0x28, 0x29, 0x2A):
                            pp += 1
                        elif pid in (0x02, 0x03, 0x08, 0x09, 0x12, 0x15,
                                     0x16, 0x17, 0x18, 0x19, 0x1A, 0x1C,
                                     0x1F, 0x20, 0x2B):
                            break
                        else:
                            break
                else:
                    pos = 2
                granted = []
                new_topics = []
                while pos + 2 <= len(body):
                    tl = struct.unpack('>H', body[pos:pos+2])[0]
                    pos += 2
                    topic = body[pos:pos+tl].decode()
                    pos += tl
                    if v5:
                        opts = body[pos]; pos += 1
                        req = opts & 0x03
                        if opts & 0x04:   # no local
                            sprows.append('nolocal=1')
                        if opts & 0x08:   # retain as published
                            sprows.append('rap=1')
                        rh = (opts >> 4) & 0x03
                        if rh:
                            sprows.append(f'rh={rh}')
                        pos = skip_props(body, pos)  # per-topic props
                    else:
                        req = body[pos] if pos < len(body) else 0
                        pos += 1
                    gq = min(req, 2)
                    granted.append(gq)
                    new_topics.append(topic)
                    with LOCK:
                        SUBS.setdefault(conn, {})[topic] = gq
                if sprows:
                    print('SUBPROPS', ' '.join(sprows), flush=True)
                if v5:
                    # SUBACK v5: packet id + props + reason codes
                    send(conn, 0x90,
                         body[:2] + b'\x00' + bytes(granted))
                else:
                    send(conn, 0x90, body[:2] + bytes(granted))
                for rt, rp in RETAINED.items():
                    if any(topic_match(t, rt) for t in new_topics):
                        rbody = struct.pack('>H', len(rt)) + rt.encode()
                        if v5:
                            rbody += b'\x00'    # empty properties
                        send(conn, 0x31,  # PUBLISH qos0 retain=1
                             rbody + rp)
            elif ptype == 3:    # PUBLISH -> qos ack + broadcast
                tl = struct.unpack('>H', body[:2])[0]
                topic = body[2:2+tl].decode()
                rest = body[2+tl:]
                flags = hdr & 0x0F
                qos = (flags >> 1) & 3
                mid = None
                if qos:
                    mid = struct.unpack('>H', rest[:2])[0]
                    rest = rest[2:]
                props_raw = b'\x00'
                if v5:
                    # v5 inserts a properties field before the payload
                    pos = 2 + tl + (2 if qos else 0)
                    pstart = pos
                    pprops, pos = parse_publish_props(body, pos)
                    props_raw = body[pstart:pos]
                    if pprops:
                        print('PUBPROPS', topic, pprops, flush=True)
                    payload = body[pos:]
                else:
                    payload = rest
                if qos == 1:
                    if v5:
                        send(conn, 0x40, struct.pack('>H', mid) + b'\x00\x00')
                    else:
                        send(conn, 0x40, struct.pack('>H', mid))   # PUBACK
                elif qos == 2:
                    if v5:
                        send(conn, 0x50, struct.pack('>H', mid) + b'\x00\x00')
                    else:
                        send(conn, 0x50, struct.pack('>H', mid))   # PUBREC
                if flags & 1:  # retain flag: store for later subscribers
                    with LOCK:
                        RETAINED[topic] = payload
                if LOGPUB[0]:
                    print('PUB %s %s' % (topic, payload.decode('utf-8', 'replace')),
                          flush=True)
                publish_to(topic, payload, qos, props_raw)
                # request/response responder: a v5 publish carrying
                # ResponseTopic + CorrelationData gets a 'pong' reply
                # on the response topic with the correlation echoed
                if (v5 and RESPONDER[0] and topic == RESPONDER[0]
                        and pprops.get('rtopic')):
                    rt = pprops['rtopic']
                    corr = bytes.fromhex(pprops.get('corr', ''))
                    rprops = b'\x00'
                    if corr:
                        pb = b'\x09' + struct.pack('>H', len(corr)) + corr
                        rprops = bytes([len(pb)]) + pb
                    print('RESPONDER reply ->', rt, flush=True)
                    publish_to(rt, b'pong', 0, rprops)
                # one-shot self-bounce: after broadcasting the trigger
                # topic, drop every client + the listener, then rebind
                # after `delay` seconds (deterministic reconnect e2e)
                if BOUNCE[0] and topic == BOUNCE[0]['topic']:
                    b = BOUNCE[0]; BOUNCE[0] = None
                    threading.Thread(target=bounce, args=(b,),
                                     daemon=True).start()
            elif ptype == 6:    # PUBREL (outbound qos2) -> PUBCOMP
                send(conn, 0x70, body[:2])
            elif ptype == 5:    # PUBREC (inbound qos2) -> PUBREL
                send(conn, 0x62, body[:2])
            elif ptype == 10:   # UNSUBSCRIBE -> UNSUBACK
                pos = skip_props(body, 2) if v5 else 2
                ntopics = 0
                while pos + 2 <= len(body):
                    tl = struct.unpack('>H', body[pos:pos+2])[0]
                    pos += 2
                    with LOCK:
                        SUBS.get(conn, {}).pop(body[pos:pos+tl].decode(),
                                               None)
                    pos += tl
                    ntopics += 1
                if v5:
                    # UNSUBACK v5: packet id + props + reason codes
                    send(conn, 0xB0,
                         body[:2] + b'\x00' + b'\x00' * ntopics)
                else:
                    send(conn, 0xB0, body[:2])
            elif ptype == 12:   # PINGREQ -> PINGRESP
                send(conn, 0xD0, b'')
            elif ptype == 14:   # DISCONNECT (graceful: no will)
                clean = True
                break
    except Exception:
        pass
    with LOCK:
        SUBS.pop(conn, None)
        CONNS.discard(conn)
        VERSIONS.pop(conn, None)
    try:
        conn.close()
    except Exception:
        pass
    # ungraceful drop: broker publishes the registered will
    if will is not None and not clean:
        wt = will['topic']
        if will['retain']:
            with LOCK:
                RETAINED[wt] = will['payload']
        publish_to(wt, will['payload'], will['qos'])

def accept_loop(s):
    while True:
        try:
            c, _ = s.accept()
        except Exception:
            return
        if WS_MODE[0]:
            try:
                c = ws_handshake(c)
            except Exception:
                try: c.close()
                except Exception: pass
                continue
        with LOCK:
            CONNS.add(c)
        threading.Thread(target=handle, args=(c,), daemon=True).start()

def bounce(b):
    """drop every client conn so they see an ungraceful close; the
    listener stays up so reconnecting clients find a live broker.
    (Closing the listener does not wake a thread blocked in
    accept(), so it is left alone.)"""
    with LOCK:
        conns = list(CONNS)
    for c in conns:
        try:
            c.shutdown(socket.SHUT_RDWR)
        except Exception:
            pass
        try:
            c.close()
        except Exception:
            pass
    print('mqtt_broker_fake bounced', flush=True)

def inject_armed(inj):
    """True once any connection holds a subscription filter matching
    the inject topic — i.e. the subscriber is ready to receive it.
    Gates the delay countdown so injects fire relative to subscriber
    readiness, not broker start (sim replay is not real-time)."""
    with LOCK:
        return any(topic_match(f, inj['topic'])
                   for fs in SUBS.values() for f in fs)

def inject_loop():
    """fire scheduled publishes: each entry {'topic','payload',
    'delay','period','next','armed'}; the delay counts from the
    moment a matching subscription appears.  period>0 reschedules,
    else one-shot."""
    while True:
        now = time.time()
        fired = False
        for inj in INJECT:
            if inj.get('done'):
                continue
            if not inj['armed']:
                if inject_armed(inj):
                    inj['armed'] = True
                    inj['next'] = now + inj['delay']
                continue
            if now >= inj['next']:
                publish_to(inj['topic'], inj['payload'].encode(), qos=0)
                print('INJECT ->', inj['topic'], inj['payload'], flush=True)
                if inj['period'] > 0:
                    inj['next'] = now + inj['period']
                else:
                    inj['done'] = True
                fired = True
        time.sleep(0.01 if fired else 0.05)

def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 11883
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(('127.0.0.1', port)); s.listen(4)
    # optional TLS: --tls <cert.pem> <key.pem> wraps the listener
    if len(sys.argv) > 4 and sys.argv[2] == '--tls':
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(sys.argv[3], sys.argv[4])
        TLSCTX[0] = ctx
        s = ctx.wrap_socket(s, server_side=True)
        print(f'mqtt_broker_fake TLS on {port}', flush=True)
    else:
        print(f'mqtt_broker_fake on {port}', flush=True)
    # optional WebSocket mode: --ws (combine with --tls for wss://)
    if '--ws' in sys.argv:
        WS_MODE[0] = True
    # optional self-bounce: --bounce <topic> <delay_s>
    if '--bounce' in sys.argv:
        i = sys.argv.index('--bounce')
        BOUNCE[0] = {'topic': sys.argv[i + 1],
                     'delay': float(sys.argv[i + 2]),
                     'port': port}
    # optional req/resp responder: --responder <request-topic>
    if '--responder' in sys.argv:
        RESPONDER[0] = sys.argv[sys.argv.index('--responder') + 1]
    # optional publish logging: --logpub prints 'PUB <topic> <payload>'
    if '--logpub' in sys.argv:
        LOGPUB[0] = True
    # optional timed injections: --inject <topic>|<payload>|<delay_s>
    # [|<period_s>]  (repeatable; period 0/absent = fire once)
    i = 0
    while i < len(sys.argv):
        if sys.argv[i] == '--inject' and i + 1 < len(sys.argv):
            spec = sys.argv[i + 1].split('|')
            if len(spec) >= 3:
                INJECT.append({
                    'topic': spec[0],
                    'payload': spec[1],
                    'delay': float(spec[2]),
                    'period': float(spec[3]) if len(spec) > 3 else 0.0,
                    'next': float('inf'),
                    'armed': False,
                    'done': False,
                })
            i += 2
        else:
            i += 1
    if INJECT:
        threading.Thread(target=inject_loop, daemon=True).start()
        print(f'mqtt_broker_fake {len(INJECT)} inject(s)', flush=True)
    SRV[0] = s
    accept_loop(s)

if __name__ == '__main__':
    main()
