#!/usr/bin/env python3
"""bacnet_test_peer.py — minimal BACnet/IP (ASHRAE 135) server for
the tc3_bacnet e2e. Binds UDP 47808 and answers:
  - Who-Is (unconfirmed svc 8) with one I-Am for device
    analogInput(0).1 / analogOutput(1).1 / device(8).1234 when the
    requested instance range covers 1234.
  - ReadProperty (svc 12): Complex-ACK with a REAL present-value
    for analogInput.1, a characterString object-name for
    device.1234, an UNSIGNED for analogOutput.1, and a BACnet
    Error for instance 9999.
  - WriteProperty (svc 15): Simple-ACK.
  - SubscribeCOV with issueConfirmedNotifications set: after the
    unconfirmed COV-Notification also emits a ConfirmedCOV-
    Notification (confirmed svc 1, own invoke id) and verifies the
    DUT's Simple-ACK.
BVLC 0x81 ucast 0x0A / bcast 0x0B, NPDU v1, APDU encodings mirror
runtime/host/src/BacnetService.cpp (verified against bacpypes3).
Usage: bacnet_test_peer.py [--seg] [PORT]
  --seg  answer ReadProperty with a segmented Complex-ACK
         (3 segments, window 4) to exercise the DUT's
         segmentation reassembler"""
import socket
import struct
import sys
import time

ARGS = [a for a in sys.argv[1:] if a != "--seg"]
SEG_MODE = "--seg" in sys.argv[1:]
PORT = int(ARGS[0]) if ARGS else 47808
DEV_OID = (8 << 22) | 1234          # device objectIdentifier
AI_OID = (0 << 22) | 1              # analogInput.1
AO_OID = (1 << 22) | 1              # analogOutput.1
VENDOR = 260                        # test vendor id
MAX_APDU = 1476
SEG = 0                             # no segmentation
REAL_215 = struct.pack(">f", 21.5)
REAL_225 = struct.pack(">f", 22.5)
UNSIGNED_7 = bytes([7])             # minimal BE unsigned
OBJNAME = b"TETH-PLC"


def u32be(b):
    return int.from_bytes(b, "big")


def rd_tag(buf, i):
    """BACnet ASN.1 tag: returns (ctx, num, payload, next_i)."""
    o = buf[i]
    i += 1
    ctx = bool(o & 0x08)
    num = o >> 4
    if num == 0x0F:
        num = buf[i]
        i += 1
    l = o & 0x07
    if l in (6, 7):
        return ctx, num, b"", i
    if l == 5:
        l = buf[i]
        i += 1
        if l == 254:
            l = (buf[i] << 8) | buf[i + 1]
            i += 2
        elif l == 255:
            l = int.from_bytes(buf[i:i + 4], "big")
            i += 4
    d = buf[i:i + l]
    return ctx, num, d, i + l


def put_app(num, payload):
    """application-class tag, payload verbatim"""
    l = len(payload)
    if l < 5:
        return bytes([(num << 4) | l]) + payload
    if l <= 253:
        return bytes([(num << 4) | 5, l]) + payload
    return bytes([(num << 4) | 5, 254, l >> 8, l & 0xFF]) + payload


def put_ctx(num, payload):
    l = len(payload)
    if l < 5:
        return bytes([0x08 | (num << 4) | l]) + payload
    if l <= 253:
        return bytes([0x08 | (num << 4) | 5, l]) + payload
    return bytes([0x08 | (num << 4) | 5, 254, l >> 8, l & 0xFF]) + payload


def npdu(payload):
    return bytes([1, 0x00]) + payload          # ver 1, no expecting-reply


def bvll(func, payload):
    body = npdu(payload)
    return bytes([0x81, func]) + struct.pack(">H", 4 + len(body)) + body


def bvll_raw(func, body):
    """BVLL header + verbatim body (no NPDU wrap) — for BBMD
    table PDUs which carry no NPDU."""
    return bytes([0x81, func]) + struct.pack(">H", 4 + len(body)) + body


def iam(iid_unused=None):
    p = put_app(12, DEV_OID.to_bytes(4, "big"))
    p += put_app(2, _min_be(MAX_APDU))
    p += put_app(2, _min_be(SEG))
    p += put_app(2, _min_be(VENDOR))
    return bvll(0x0A, bytes([0x10, 0x00]) + p)  # unconfirmed, svc I-Am


def _min_be(v):
    if v == 0:
        return b"\x00"
    out = bytearray()
    while v:
        out.insert(0, v & 0xFF)
        v >>= 8
    return bytes(out)


def parse_confirmed(pkt):
    """pkt starts at APDU. Returns (invoke_id, service, params)."""
    b0 = pkt[0]
    if b0 >> 4 != 0:
        return None
    iid = pkt[2]
    svc = pkt[3]
    params = []
    i = 4
    while i < len(pkt):
        ctx, num, d, i = rd_tag(pkt, i)
        params.append((ctx, num, d))
    return iid, svc, params


def complex_ack(iid, svc, oid, propid, value_app):
    p = put_ctx(0, oid.to_bytes(4, "big"))
    p += put_ctx(1, _min_be(propid))
    p += value_app                            # Any: application tag
    return bvll(0x0A, bytes([0x30, iid, svc]) + p)


def complex_ack_seg(iid, svc, oid, propid, value_app, addr, sock):
    """Segmented Complex-ACK (ASHRAE 135 20.1.3): the parameter
    list is split across 3 segments; every segment repeats the
    [invoke][seq][win][svc] header (verified against bacpypes3).
    Window 4 >= segment count, so all segments go out at once —
    the DUT's Segment-ACKs are logged but not required."""
    p = put_ctx(0, oid.to_bytes(4, "big"))
    p += put_ctx(1, _min_be(propid))
    p += value_app                            # Any: application tag
    nseg = 3
    for k in range(nseg):
        chunk = p[k * len(p) // nseg:(k + 1) * len(p) // nseg]
        mor = 0x04 if k < nseg - 1 else 0x00  # more-follows bit
        apdu = bytes([0x30 | 0x08 | mor, iid, k, 4, svc]) + chunk
        sock.sendto(bvll(0x0A, apdu), addr)
    print(f"segcomplexack -> {addr} invoke={iid} svc={svc} "
          f"segs={nseg} params={len(p)}", flush=True)


def rd_tagx(buf, i):
    """like rd_tag but also returns the lvt (6=open, 7=close)."""
    o = buf[i]
    i += 1
    ctx = bool(o & 0x08)
    num = o >> 4
    if num == 0x0F:
        num = buf[i]
        i += 1
    l = o & 0x07
    if l in (6, 7):
        return ctx, num, l, b"", i
    if l == 5:
        l = buf[i]
        i += 1
        if l == 254:
            l = (buf[i] << 8) | buf[i + 1]
            i += 2
        elif l == 255:
            l = int.from_bytes(buf[i:i + 4], "big")
            i += 4
    d = buf[i:i + l]
    return ctx, num, l, d, i + l


def parse_rpm_params(raw):
    """ReadPropertyMultiple request params (body after
    [invoke][svc]): concatenated ReadAccessSpecification blocks —
    ctx0 objectIdentifier, ctx1 open listOfPropertyReferences {
    ctx0 propertyIdentifier, [ctx1 arrayIndex] } ctx1 close.
    Returns [(oid, [(propid, idx_or_None), ...]), ...]."""
    specs = []
    cur = None
    inrefs = False
    ref = None
    i = 0
    while i < len(raw):
        ctx, num, l, d, j = rd_tagx(raw, i)
        i = j
        if l == 6:                          # constructed open
            if ctx and num == 1 and cur is not None and not inrefs:
                inrefs = True
            continue
        if l == 7:                          # constructed close
            if ctx and num == 1 and inrefs:
                inrefs = False
                if ref is not None:
                    cur[1].append(ref)
                    ref = None
            continue
        if not inrefs:
            if ctx and num == 0 and len(d) == 4:
                cur = [u32be(d), []]
                specs.append(cur)
        else:
            if ctx and num == 0:
                if ref is not None:
                    cur[1].append(ref)
                ref = [u32be(d), None]
            elif ctx and num == 1 and ref is not None:
                ref[1] = u32be(d)
                cur[1].append(ref)
                ref = None
    return specs


def rpm_value(oid, propid):
    """same property table as the svc-12 handler, as app-tag
    payload bytes (without the tag header)."""
    if oid == AI_OID and propid == 85:
        return put_app(4, REAL_215)
    if oid == AO_OID and propid == 85:
        return put_app(2, UNSIGNED_7)
    if oid == DEV_OID and propid == 77:
        return put_app(7, OBJNAME)
    return None


def rpm_ack(iid, svc, specs):
    """Complex-ACK for ReadPropertyMultiple: per spec a
    ReadAccessResult — ctx0 objectIdentifier, ctx1 open
    listOfResults { ctx2 propertyIdentifier, [ctx3 arrayIndex],
    ctx4 open propertyValue | ctx5 open propertyAccessError }
    ctx1 close.  Unknown props get errorClass device(1) /
    errorCode unknownProperty(32)."""
    p = b""
    for oid, refs in specs:
        p += put_ctx(0, oid.to_bytes(4, "big"))
        inner = b""
        for propid, idx in refs:
            inner += put_ctx(2, _min_be(propid))
            if idx is not None:
                inner += put_ctx(3, _min_be(idx))
            val = rpm_value(oid, propid)
            if val is None:
                inner += (b"\x5e" + put_app(9, b"\x01") +
                          put_app(9, b"\x20") + b"\x5f")
            else:
                inner += b"\x4e" + val + b"\x4f"
        p += b"\x1e" + inner + b"\x1f"
    return bvll(0x0A, bytes([0x30, iid, svc]) + p)


def simple_ack(iid, svc):
    return bvll(0x0A, bytes([0x20, iid, svc]))


def evt_alarm_ack(iid, svc):
    """GetAlarmSummaryACK (svc 3): listOfAlarmSummaries is a bare
    SequenceOf — each GetAlarmSummaryAlarmSummary is flat
    application tags {app12 objectIdentifier, app9 alarmState,
    app8 acknowledgedTransitions}.  Two entries: analogInput.1
    offnormal(2)/to-offnormal, analogOutput.1 fault(1)/to-normal."""
    p = b""
    for oid, state, bits in ((AI_OID, 2, b"\x05\x80"),
                             (AO_OID, 1, b"\x05\x20")):
        p += put_app(12, oid.to_bytes(4, "big"))
        p += put_app(9, bytes([state]))
        p += put_app(8, bits)               # [unused=5][data]
    return bvll(0x0A, bytes([0x30, iid, svc]) + p)


def evt_info_ack(iid, svc):
    """GetEventInformationACK (svc 29): ctx0-open
    listOfEventSummaries of flat context-tagged summaries
    {ctx0 objid, ctx1 eventState, ctx2 ackedTransitions,
    ctx3 eventTimestamps, ctx4 notifyType, ctx5 eventEnable,
    ctx6 eventPriorities}, ctx0 close, ctx1 moreEvents.
    One analogInput.1 offnormal summary + moreEvents=true."""
    s = put_ctx(0, AI_OID.to_bytes(4, "big"))
    s += put_ctx(1, b"\x02")                # eventState offnormal
    s += put_ctx(2, b"\x05\x80")            # acked to-offnormal
    s += b"\x3e" + put_ctx(0, bytes([10, 0, 0, 0])) + b"\x3f"
    # eventTimestamps: TimeStamp 'time' choice = ctx0 Time 10:00:00
    s += put_ctx(4, b"\x01")                # notifyType event
    s += put_ctx(5, b"\x05\x20")            # eventEnable to-normal
    s += b"\x6e" + put_app(2, b"\x05") + b"\x6f"  # priorities [5]
    p = b"\x0e" + s + b"\x0f"               # ctx0 open/close
    p += put_ctx(1, b"\xff")                # moreEvents true
    return bvll(0x0A, bytes([0x30, iid, svc]) + p)


def parse_ack_alarm_params(raw):
    """AcknowledgeAlarm params: ctx0 procId, ctx1 objid, ctx2
    eventState, ctx3 timestamp (constructed), ctx4 source
    characterString, ctx5 timeOfAck (constructed).  Returns a
    dict of the scalar fields for logging."""
    out = {}
    i = 0
    while i < len(raw):
        ctx, num, l, d, j = rd_tagx(raw, i)
        i = j
        if l in (6, 7):
            continue                        # timestamp wrappers
        if not ctx:
            continue
        if num == 0:
            out["proc"] = u32be(d)
        elif num == 1 and len(d) == 4:
            out["obj"] = u32be(d)
        elif num == 2:
            out["state"] = u32be(d)
        elif num == 4 and d:
            off = 1 if d[0] in (0, 1) else 0
            out["src"] = d[off:]
    return out


def error_ack(iid, svc):
    # Error: type 5, invoke, service, error-class(enum), error-code(enum)
    p = put_app(9, b"\x01")                    # class: device(1)
    p += put_app(9, b"\x1F")                   # code: unknownObject(31)
    return bvll(0x0A, bytes([0x50, iid, svc]) + p)


SUBS = {}          # addr -> {"proc": int, "mon": int, "conf": bool,
                   #         "emit_at": float}
REAL_215_F = REAL_215
CONF_INVOKE = [0]  # next invoke id for confirmed COV notifications
PENDING_ACK = {}   # invoke id -> addr awaiting the DUT's Simple-ACK


def cov_notify(addr):
    """UnconfirmedCOVNotification for the stored subscription."""
    sub = SUBS.get(addr)
    if not sub:
        return
    p = put_ctx(0, _min_be(sub["proc"]))
    p += put_ctx(1, DEV_OID.to_bytes(4, "big"))
    p += put_ctx(2, sub["mon"].to_bytes(4, "big"))
    p += put_ctx(3, _min_be(600))
    vals = put_ctx(0, _min_be(85))             # present-value
    vals += b"\x2e"                            # ctx2 open
    vals += put_app(4, REAL_215_F)             # REAL value
    vals += b"\x2f"                            # ctx2 close
    p += b"\x4e" + vals + b"\x4f"              # ctx4 open/close
    pkt = bvll(0x0A, bytes([0x10, 2]) + p)
    sock_g.sendto(pkt, addr)
    print(f"covnotify -> {addr} mon={sub['mon']}", flush=True)


def cov_notify_conf(addr):
    """ConfirmedCOVNotification (confirmed svc 1) for the stored
    subscription — the DUT must answer with a Simple-ACK."""
    sub = SUBS.get(addr)
    if not sub:
        return
    CONF_INVOKE[0] = (CONF_INVOKE[0] + 1) & 0xFF or 1
    inv = CONF_INVOKE[0]
    PENDING_ACK[inv] = addr
    p = put_ctx(0, _min_be(sub["proc"]))
    p += put_ctx(1, DEV_OID.to_bytes(4, "big"))
    p += put_ctx(2, sub["mon"].to_bytes(4, "big"))
    p += put_ctx(3, _min_be(600))
    vals = put_ctx(0, _min_be(85))             # present-value
    vals += b"\x2e"                            # ctx2 open
    vals += put_app(4, REAL_225)               # REAL 22.5 value
    vals += b"\x2f"                            # ctx2 close
    p += b"\x4e" + vals + b"\x4f"              # ctx4 open/close
    # confirmed request: type 0, unsegmented/1476, invoke, svc 1
    pkt = bvll(0x0A, bytes([0x00, 0x04, inv, 1]) + p)
    sock_g.sendto(pkt, addr)
    print(f"covconfnotify -> {addr} invoke={inv} "
          f"mon={sub['mon']}", flush=True)


def ihave(addr):
    """I-Have: deviceIdentifier, objectIdentifier, objectName."""
    p = put_app(12, DEV_OID.to_bytes(4, "big"))
    p += put_app(12, AI_OID.to_bytes(4, "big"))
    p += put_app(7, b"\x00" + OBJNAME)         # ANSI charstring
    pkt = bvll(0x0A, bytes([0x10, 1]) + p)
    sock_g.sendto(pkt, addr)
    print(f"ihave -> {addr}", flush=True)


def evt_params(proc=77, mtext=b"OVERLOAD", nclass=5):
    """EventNotificationParameters (context-tagged sequence):
    ctx0 processIdentifier, ctx1 device.1234, ctx2
    analogInput.1, ctx3 timestamp 'time' 10:00:00, ctx4
    notificationClass, ctx5 priority=7, ctx6 eventType
    changeOfValue(2), ctx7 messageText, ctx8
    notifyType event(1), ctx9 ackRequired true, ctx10
    fromState normal(0), ctx11 toState offnormal(2), ctx12
    eventValues = changeOfValue { newValue changedValue REAL
    21.5, statusFlags inAlarm } — wire layout verified against
    bacpypes3 EventNotificationParameters.encode()."""
    p = put_ctx(0, _min_be(proc))
    p += put_ctx(1, DEV_OID.to_bytes(4, "big"))
    p += put_ctx(2, AI_OID.to_bytes(4, "big"))
    p += b"\x3e" + put_ctx(0, bytes([10, 0, 0, 0])) + b"\x3f"
    p += put_ctx(4, _min_be(nclass))
    p += put_ctx(5, _min_be(7))
    p += put_ctx(6, b"\x02")                   # changeOfValue
    p += put_ctx(7, b"\x00" + mtext)           # ANSI charstring
    p += put_ctx(8, b"\x01")                   # notifyType event
    p += put_ctx(9, b"\xff")                   # ackRequired true
    p += put_ctx(10, b"\x00")                  # fromState normal
    p += put_ctx(11, b"\x02")                  # toState offnormal
    # eventValues ctx12: open(2) changeOfValue { open(0)
    # newValue { ctx1 changedValue REAL }, ctx1 statusFlags }
    vals = b"\x2e"
    vals += b"\x0e" + put_ctx(1, REAL_215) + b"\x0f"
    vals += put_ctx(1, b"\x04\x80")            # statusFlags inAlarm
    vals += b"\x2f"
    p += b"\xce" + vals + b"\xcf"
    return p


def evt_notify(addr):
    """UnconfirmedEventNotification (unconfirmed svc 3)."""
    pkt = bvll(0x0A, bytes([0x10, 3]) + evt_params())
    sock_g.sendto(pkt, addr)
    print(f"evtnotify -> {addr}", flush=True)


def evt_notify_conf(addr):
    """ConfirmedEventNotification (confirmed svc 2, own invoke
    id) — the DUT must answer with a Simple-ACK."""
    CONF_INVOKE[0] = (CONF_INVOKE[0] + 1) & 0xFF or 1
    inv = CONF_INVOKE[0]
    PENDING_ACK[inv] = addr
    pkt = bvll(0x0A, bytes([0x00, 0x04, inv, 2]) + evt_params())
    sock_g.sendto(pkt, addr)
    print(f"evtconfnotify -> {addr} invoke={inv}", flush=True)


# ---- mini-BBMD / Foreign-Device side (ABI v6) ----
# The DUT registers as a foreign device; this peer answers
# Register-FD with a BVLL Result (func 0, code 0x0000 — 0x0030 is
# the NAK a non-BBMD returns, per ASHRAE 135 J.2.1.1 / bacpypes3)
# and then pushes EventNotifications to it as Forwarded-NPDU
# (func 4): BVLL header + 6-octet bvlciAddress (IPv4 + port BE =
# the "original sender", i.e. this peer) + inner NPDU + APDU.
FD = {"addr": None, "fwd_at": 0.0, "sent": False}

# ---- FD side toward the DUT-as-BBMD (ABI v7) ----
# The DUT enables its BBMD role; this peer registers itself as a
# foreign device (Register-FD func 5), exercises the FDT/BDT table
# ops, sends a Distribute-Broadcast (func 9) that the BBMD must
# fan out — the BDT entry points back at this peer so the
# Forwarded-NPDU (func 4) copy is observable — then unregisters
# and re-registers so the FDT is non-empty when the case samples
# the BBMD_* counters.  Ops are armed off the first SubscribeCOV
# (which reveals the DUT listener address).
DUT = {"addr": None}
BBMD_OPS = []          # [(fire_time, tag, bytes)] armed once
BBMD_FIRED = {"n": 0}


def _bbmd_arm(t0):
    """schedule the FD-side table-op sequence against the DUT."""
    if BBMD_OPS:
        return
    dut = DUT["addr"]
    regfd = lambda ttl: bvll_raw(0x05, struct.pack(">H", ttl))
    BBMD_OPS.extend([
        (t0 + 0.2, "bbmdregfd", regfd(60)),
        (t0 + 0.4, "bbmdreadfdt", bvll_raw(0x06, b"")),
        (t0 + 0.6, "bbmdwritebdt",
         bvll_raw(0x01, bytes([127, 0, 0, 1]) +
                  PORT.to_bytes(2, "big") + b"\xff\xff\xff\xff")),
        (t0 + 0.8, "bbmdreadbdt", bvll_raw(0x02, b"")),
        (t0 + 1.0, "bbmddelfdt",
         bvll_raw(0x08, bytes([127, 0, 0, 1]) +
                  PORT.to_bytes(2, "big"))),
        (t0 + 1.1, "bbmdregfd0", regfd(0)),   # unregister: absent
        (t0 + 1.2, "bbmdregfd2", regfd(60)),  # -> re-register
        # Distribute-Broadcast: unconfirmed Who-Is NPDU; the BBMD
        # delivers locally and fans out — BDT points back here so
        # exactly one Forwarded-NPDU copy arrives
        (t0 + 1.4, "bbmddistbcast",
         bvll_raw(0x09, npdu(bytes([0x10, 8]) +
                             put_ctx(0, _min_be(1234)) +
                             put_ctx(1, _min_be(1234))))),
    ])


def parse_table_ack(body):
    """FDT-ACK/BDT-ACK body: 10-octet rows -> list of
    (ip_str, port, rest6) where rest6 is the raw trailing 6
    octets (FDT: ttl+remain BE; BDT: netmask BE u32)."""
    rows = []
    for i in range(0, len(body) - 9, 10):
        ip = socket.inet_ntoa(body[i:i + 4])
        port = (body[i + 4] << 8) | body[i + 5]
        rows.append((ip, port, body[i + 6:i + 10]))
    return rows


def fwd_npdu(apdu):
    """Wrap an APDU in NPDU + Forwarded-NPDU addressed from
    127.0.0.1:PORT (this peer = the foreign-network sender)."""
    addr6 = bytes([127, 0, 0, 1]) + PORT.to_bytes(2, "big")
    return bvll_raw(0x04, addr6 + npdu(apdu))


def fwd_evt_notify(addr, proc=87, mtext=b"FD-UNC", nclass=8):
    """Forwarded unconfirmed EventNotification (svc 3)."""
    apdu = bytes([0x10, 3]) + evt_params(proc, mtext, nclass)
    sock_g.sendto(fwd_npdu(apdu), addr)
    print(f"fwd-evtnotify proc={proc} -> {addr}", flush=True)


def fwd_evt_notify_conf(addr, proc=88, mtext=b"FD-FWD", nclass=9):
    """Forwarded confirmed EventNotification (confirmed svc 2) —
    the DUT must Simple-ACK the embedded source address."""
    CONF_INVOKE[0] = (CONF_INVOKE[0] + 1) & 0xFF or 1
    inv = CONF_INVOKE[0]
    PENDING_ACK[inv] = addr
    apdu = bytes([0x00, 0x04, inv, 2]) + \
        evt_params(proc, mtext, nclass)
    sock_g.sendto(fwd_npdu(apdu), addr)
    print(f"fwd-evtconf proc={proc} invoke={inv} -> {addr}",
          flush=True)


sock_g = None


def name_matches(want, have):
    return want == b"" or want.lower() == have.lower()


def handle(pkt, addr, sock):
    if len(pkt) < 6 or pkt[0] != 0x81:
        return
    func = pkt[1]
    blen = (pkt[2] << 8) | pkt[3]
    if blen < 4 or blen > len(pkt):
        return
    if func == 0x05:                        # Register-FD (BBMD)
        ttl = ((pkt[4] << 8) | pkt[5]) if len(pkt) >= 6 else -1
        print(f"regfd ttl={ttl} from={addr}", flush=True)
        # Result 0x0000 = accepted; 0x0030 is the NAK a plain
        # (non-BBMD) stack returns — this peer IS the BBMD here
        sock.sendto(bvll_raw(0x00, b"\x00\x00"), addr)
        if FD["addr"] != addr:   # TTL refreshes keep the pending
            FD["addr"] = addr    # fwd batch armed by the sub
            FD["sent"] = False
            FD["fwd_at"] = 0.0
        return
    if func == 0x00:                        # BVLL Result (BBMD->us)
        code = ((pkt[4] << 8) | pkt[5]) if len(pkt) >= 6 else -1
        print(f"bbmdresult code={code} <- {addr}", flush=True)
        return
    if func == 0x07:                        # FDT-ACK
        rows = parse_table_ack(pkt[4:blen])
        ok = any(r[0] == "127.0.0.1" and r[1] == PORT
                 for r in rows)
        ttl = rows[0][2][0] << 8 | rows[0][2][1] if rows else -1
        print(f"bbmdfdt n={len(rows)} self={ok} ttl={ttl} "
              f"<- {addr}", flush=True)
        return
    if func == 0x03:                        # BDT-ACK
        rows = parse_table_ack(pkt[4:blen])
        ok = any(r[0] == "127.0.0.1" and r[1] == PORT and
                 r[2] == b"\xff\xff\xff\xff" for r in rows)
        print(f"bbmdrbdt n={len(rows)} entry={ok} <- {addr}",
              flush=True)
        return
    if func == 0x04:                        # Forwarded-NPDU (BBMD)
        # 6-octet bvlciAddress then NPDU; log the inner service
        if blen >= 12:
            npdu_off = 10
            if pkt[npdu_off] == 1 and npdu_off + 1 < blen:
                apdu = pkt[npdu_off + 2:blen]
                if apdu and apdu[0] >> 4 == 1 and len(apdu) > 1:
                    print(f"bbmdfwd svc={apdu[1]} <- {addr}",
                          flush=True)
        return
    i = 4
    if i + 2 > len(pkt) or pkt[i] != 1:
        return
    ctrl = pkt[i + 1]
    i += 2
    if ctrl & 0x20:                            # DNET present
        dlen = pkt[i + 2]
        i += 3 + dlen + 1
    if ctrl & 0x08:                            # SNET present
        slen = pkt[i + 2]
        i += 3 + slen
    if i >= len(pkt):
        return
    b0 = pkt[i]
    atype = b0 >> 4
    body = pkt[i:]

    if atype == 1:                             # unconfirmed request
        svc = body[1] if len(body) > 1 else None
        if svc == 8:                           # Who-Is
            lo, hi = 0, 0xFFFFFFFF
            j = 2
            while j < len(body):
                ctx, num, d, j = rd_tag(body, j)
                if ctx and num == 0:
                    lo = u32be(d)
                elif ctx and num == 1:
                    hi = u32be(d)
            inst = DEV_OID & 0x3FFFFF
            if lo <= inst <= hi:
                sock.sendto(iam(), addr)
        elif svc == 7:                         # Who-Has
            lo, hi = 0, 0xFFFFFFFF
            want = b""
            j = 2
            while j < len(body):
                ctx, num, d, j = rd_tag(body, j)
                if ctx and num == 0:
                    lo = u32be(d)
                elif ctx and num == 1:
                    hi = u32be(d)
                elif ctx and num == 2 and len(d) == 4:
                    pass                        # objectIdentifier
                elif ctx and num == 3 and d:
                    want = d[1:] if d[0] in (0, 1) else d
            inst = DEV_OID & 0x3FFFFF
            print(f"whohas name={want!r} range={lo}..{hi} "
                  f"from={addr}", flush=True)
            if lo <= inst <= hi and name_matches(want, OBJNAME):
                ihave(addr)
        return

    if atype == 4:                             # Segment-ACK
        if len(body) >= 4:
            print(f"segack seq={body[2]} win={body[3]} "
                  f"nak={bool(b0 & 0x02)} from={addr}", flush=True)
        return

    if atype == 2:                             # Simple-ACK
        if len(body) >= 3 and body[1] in PENDING_ACK:
            svc = body[2]
            tag = "covconfack" if svc == 1 else "evtconfack"
            print(f"{tag} svc={svc} <- {PENDING_ACK.pop(body[1])}",
                  flush=True)
        return

    if atype != 0:                             # only confirmed reqs left
        return
    parsed = parse_confirmed(body)
    if not parsed:
        return
    iid, svc, params = parsed
    if svc == 14:                            # ReadPropertyMultiple
        specs = parse_rpm_params(body[4:])
        print(f"rpm specs={[(hex(o), r) for o, r in specs]} "
              f"from={addr}", flush=True)
        sock.sendto(rpm_ack(iid, svc, specs), addr)
        return
    if svc == 3:                             # GetAlarmSummary
        print(f"alarmsum from={addr}", flush=True)
        sock.sendto(evt_alarm_ack(iid, svc), addr)
        return
    if svc == 29:                            # GetEventInformation
        print(f"evtinfo from={addr}", flush=True)
        sock.sendto(evt_info_ack(iid, svc), addr)
        return
    if svc == 0:                             # AcknowledgeAlarm
        pa = parse_ack_alarm_params(body[4:])
        print(f"ackalarm {pa} from={addr}", flush=True)
        sock.sendto(simple_ack(iid, svc), addr)
        return
    objid = propid = None
    aval = None
    proc = life = None
    mon = None
    conf = False
    for ctx, num, d in params:
        if ctx and num == 0 and len(d) <= 4:
            if svc == 5:
                proc = u32be(d)
            else:
                objid = u32be(d) if len(d) == 4 else objid
        elif ctx and num == 1:
            if svc == 5:
                mon = u32be(d) if len(d) == 4 else mon
            else:
                propid = u32be(d)
        elif ctx and num == 2 and svc == 5:
            conf = bool(d) and d[0] != 0     # issueConfirmedNotifications
        elif ctx and num == 3 and svc == 5:
            life = u32be(d)
        elif not ctx:
            aval = (num, d)
    if svc == 5:                              # SubscribeCOV
        print(f"covsub proc={proc} mon={mon} life={life} conf={conf} "
              f"from={addr}", flush=True)
        # the SubscribeCOV source is the DUT listener — arm the
        # FD-side BBMD table-op sequence against it (once)
        if DUT["addr"] is None:
            DUT["addr"] = addr
            _bbmd_arm(__import__("time").time())
        if mon is None:
            sock.sendto(error_ack(iid, svc), addr)
        elif not life:                       # 0 or absent = cancel
            SUBS.pop(addr, None)
            sock.sendto(simple_ack(iid, svc), addr)
        else:
            emit_at = __import__("time").time() + 0.4
            SUBS[addr] = {"proc": proc or 0, "mon": mon, "conf": conf,
                          "emit_at": emit_at}
            # arm the Forwarded-NPDU batch behind the subscription
            # emits so the DUT's event queue sees the direct
            # notifications first (deterministic order)
            if FD["addr"] == addr:
                FD["fwd_at"] = emit_at + 0.3
            sock.sendto(simple_ack(iid, svc), addr)
    elif svc == 12:                              # ReadProperty
        if objid == (0 << 22) | 9999 or objid == 9999:
            sock.sendto(error_ack(iid, svc), addr)
        elif objid == AI_OID and propid == 85:
            if SEG_MODE:
                complex_ack_seg(iid, svc, objid, propid,
                                put_app(4, REAL_215), addr, sock)
            else:
                sock.sendto(complex_ack(iid, svc, objid, propid,
                                        put_app(4, REAL_215)), addr)
        elif objid == AO_OID and propid == 85:
            sock.sendto(complex_ack(iid, svc, objid, propid,
                                    put_app(2, UNSIGNED_7)), addr)
        elif objid == DEV_OID and propid == 77:
            sock.sendto(complex_ack(iid, svc, objid, propid,
                                    put_app(7, OBJNAME)), addr)
        else:
            sock.sendto(error_ack(iid, svc), addr)
    elif svc == 15:                            # WriteProperty
        sock.sendto(simple_ack(iid, svc), addr)


def main():
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    except OSError:
        pass
    sock.bind(("0.0.0.0", PORT))
    sock.settimeout(0.2)
    global sock_g
    sock_g = sock
    print(f"bacnet peer on udp/{PORT}", flush=True)
    import time
    while True:
        now = time.time()
        for a, s in list(SUBS.items()):
            if now >= s["emit_at"]:
                s["emit_at"] = now + 30.0   # one-shot; re-arm far out
                try:
                    cov_notify(a)
                    if s.get("conf"):
                        cov_notify_conf(a)
                    evt_notify(a)
                    evt_notify_conf(a)
                except Exception as e:
                    print(f"covnotify error: {e}", flush=True)
        if (FD["addr"] and not FD["sent"] and FD["fwd_at"]
                and now >= FD["fwd_at"]):
            FD["sent"] = True
            try:
                fwd_evt_notify(FD["addr"])
                fwd_evt_notify_conf(FD["addr"])
            except Exception as e:
                print(f"fwdnotify error: {e}", flush=True)
        while (BBMD_OPS and BBMD_OPS[0][0] <= now and
               DUT["addr"] is not None):
            _, tag, blob = BBMD_OPS.pop(0)
            BBMD_FIRED["n"] += 1
            try:
                sock_g.sendto(blob, DUT["addr"])
                print(f"{tag} -> {DUT['addr']}", flush=True)
            except Exception as e:
                print(f"{tag} error: {e}", flush=True)
        try:
            pkt, addr = sock.recvfrom(4096)
        except socket.timeout:
            continue
        try:
            handle(pkt, addr, sock)
        except Exception as e:
            print(f"peer error: {e}", flush=True)


if __name__ == "__main__":
    main()
