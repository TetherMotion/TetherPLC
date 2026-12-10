#!/usr/bin/env python3
"""rt_offsets.py — verify and regenerate hard-coded FB member offsets
in compiler/tplc-rt against the compiler-computed layouts.

The rt mirrors builtin FB layouts as hand-written byte constants.
Layout truth is computed in tplc-mir (see examples/dump_layouts).
This tool:

  verify    — compare every mappable constant with the computed
              layout; report drift.  Exit 1 on any mismatch.
  write     — rewrite constant values in place from the computed
              layout (used after the string-ABI format change).

Mapping rules:
  - constants are PREFIX_MEMBER; the per-file table below maps each
    prefix to its builtin FB type.
  - public members match case-sensitively; hidden layout members
    (`__last_exec`, `__resp`, …) match case-insensitively with
    underscores ignored (`SO_LAST_EXEC`, `HA_RESP`).
  - string members: the rt uses two constants per string in most
    files — the data offset (member_off + lenwidth) and a *_LEN
    constant at member_off.  In files without a paired *_LEN constant
    (notably ha_api), a bare string constant is the len-position.
  - constants whose suffix matches no member of the FB (state machine
    ids, vtable slots, sizes) are ignored — verification is opt-in by
    name, so a constant only needs to be correct when it IS a mirror.

lenwidth is 2 after the wide-format string-ABI migration.  It remains
a parameter so the pre-migration world can be reconstructed when
archaeologising older commits.
"""
import re, subprocess, sys, glob
from collections import defaultdict

# prefix → builtin FB type, per rt file.  multi-FB files split by prefix.
MAP = {
    'ads.rs': {'ADS': 'FB_Ads', 'AD': 'FB_Ads'},
    'aes70.rs': {'A7': 'FB_Aes70'},
    'bacnet.rs': {'BAC': 'FB_Bacnet'},
    'db.rs': {'DB': 'FB_Db'},
    'dmx.rs': {'DX': 'FB_Dmx'},
    'eip.rs': {'EIP': 'FB_Eip'},
    'en_ocean.rs': {'ENO': 'FB_EnOcean'},
    'event_log.rs': {'EV': 'FB_EventLog'},
    'ftp.rs': {'FTPC': 'FB_FtpConn', 'FTC': 'FB_FtpCmd', 'FTX': 'FB_FtpXfer'},
    'genibus.rs': {'GEN': 'FB_Genibus'},
    'ha_api.rs': {'HA': 'FB_HaApi'},
    'http.rs': {'HTTP': 'FB_HttpRequest'},
    'iec61850.rs': {'IEC': 'FB_Iec61850'},
    'iec870.rs': {'I70C': 'FB_Iec870Conn', 'I70T': 'FB_Iec870Tx', 'I70R': 'FB_Iec870Rx', 'I70': 'FB_Iec870Conn'},
    'iof.rs': {'IOF': 'FB_Iof', 'IO': 'FB_Iof'},
    'mbus.rs': {'MBUS': 'FB_Mbus', 'MB': 'FB_Mbus'},
    'modbus.rs': {'MB': 'FB_Modbus'},
    'modbus_rtu.rs': {'MRT': 'FB_ModbusRtu', 'MB': 'FB_ModbusRtu'},
    'mpbus.rs': {'MPB': 'FB_Mpbus'},
    'mqtt.rs': {'MQ': 'FB_Mqtt'},
    'nci_chan.rs': {'NC': 'FB_NciChan'},
    'ocpp.rs': {'OC': 'FB_Ocpp'},
    'pjlink.rs': {'PJL': 'FB_Pjlink'},
    'profinet.rs': {'PN': 'FB_Profinet'},
    's5.rs': {'S5C': 'FB_S5Conn', 'S5I': 'FB_S5Io', 'S5': 'FB_S5Conn'},
    's7.rs': {'S7C': 'FB_S7Conn', 'S7I': 'FB_S7Io', 'S7': 'FB_S7Conn'},
    'sacn.rs': {'SRC': 'FB_SacnSource', 'SACN': 'FB_SacnSource'},  # RCV audited manually: input RCV_UNIVERSE collides with output UNIVERSE after prefix stripping
    'serial.rs': {'SER': 'FB_Serial', 'SE': 'FB_Serial'},
    'smtp.rs': {'SMTP': 'FB_SmtpSend'},
    'socket.rs': {'SO': 'FB_Socket'},
    'soe.rs': {'SOE': 'FB_Soe'},
    'sym.rs': {'SY': 'FB_Sym'},
    'ua_client.rs': {'UA': 'FB_UaClient', 'UAV': 'FB_UaClient'},
    'xml_srv.rs': {'XS': 'FB_XmlSrv'},
}

CONST_RE = re.compile(r'(?:pub\(crate\)\s+)?const\s+([A-Z][A-Z0-9]*)_([A-Z0-9_]+):\s*usize\s*=\s*(\d+);')

def load_layouts():
    out = subprocess.run(['./compiler/target/debug/examples/dump_layouts'],
                         capture_output=True, text=True, check=True).stdout
    lay = defaultdict(dict)
    for line in out.strip().split('\n'):
        fb, member, off, size, kind = line.split()
        lay[fb][member] = (int(off), int(size), kind)
    return lay

def norm(name):
    """layout-member comparison key: hidden members are lowercase and
    use leading/interior underscores differently from rt constants."""
    return name.lower().replace('_', '')

ALIASES = {
    # rt constant shorthand -> layout member name
    'TO': 'RCPT', 'PASS': 'PASSWORD',
    'TLSCA': 'TLSCAFILE', 'TLSCERT': 'TLSCERTFILE', 'TLSKEY': 'TLSKEYFILE',
}

def find_member(lmembers, cname):
    """Find the layout member mirrored by constant suffix cname.
    Exact public names win; otherwise require a unique normalized hit."""
    cname = ALIASES.get(cname, cname)
    if cname in lmembers:
        return cname
    n = norm(cname)
    hits = [m for m in lmembers if norm(m) == n]
    if len(hits) == 1:
        return hits[0]
    return None

def main():
    mode = sys.argv[1] if len(sys.argv) > 1 else 'verify'
    lenwidth = int(sys.argv[2]) if len(sys.argv) > 2 else 2
    lay = load_layouts()
    bad = checked = skipped = 0
    for path in sorted(glob.glob('compiler/tplc-rt/src/*.rs')):
        fname = path.split('/')[-1]
        if fname not in MAP:
            continue
        fmap = MAP[fname]
        txt = open(path).read()
        out_txt = txt
        edits = []
        matches = list(CONST_RE.finditer(txt))
        # constant suffixes present in this file, used to infer whether
        # bare string constants are len-position or data-position mirrors.
        suffixes = {m.group(2) for m in matches}
        for m in matches:
            pref, c_suffix, val = m.group(1), m.group(2), int(m.group(3))
            fb = fmap.get(pref)
            if not fb or fb not in lay:
                continue
            lmembers = lay[fb]

            is_len = c_suffix.endswith('_LEN')
            stem = c_suffix[:-4] if is_len else c_suffix
            member = find_member(lmembers, stem)
            # A *_LEN constant whose stem is a string is the string's
            # length-position mirror even if a scalar member normalizes
            # to the same name (VAL_LEN vs VALLEN).  Only when no such
            # string exists is it a direct scalar mirror.
            direct = find_member(lmembers, c_suffix)
            if direct and lmembers[direct][2] not in ('str', 'wstr'):
                # An exact scalar member always wins (MQTT genuinely has
                # M5PUBCORR_LEN beside string M5PUBCORR).  Normalized
                # scalar hits only win when the *_LEN stem is not a
                # string (VAL_LEN/VALLEN-style internal mirrors).
                exact_scalar = c_suffix in lmembers
                string_stem = is_len and member and lmembers[member][2] in ('str', 'wstr')
                if exact_scalar or not string_stem:
                    member = direct
                    is_len = False
            if not member:
                skipped += 1
                continue
            off, size, kind = lmembers[member]

            if kind in ('str', 'wstr'):
                if is_len:
                    expect = off
                elif (stem + '_LEN') not in suffixes:
                    # files without paired *_LEN constants use the bare
                    # constant as the string base/length position.
                    expect = off
                else:
                    expect = off + lenwidth
            else:
                expect = off

            checked += 1
            if expect != val:
                bad += 1
                if mode == 'verify':
                    print(f'{fname}:{pref}_{c_suffix} = {val}, layout says {expect} ({fb}.{member})')
                else:
                    edits.append((m.span(), val, expect, f'{pref}_{c_suffix}'))
        if mode == 'write' and edits:
            # apply from the end backwards to keep spans valid
            for (s, e), old, new, nm in sorted(edits, reverse=True):
                seg = out_txt[s:e]
                out_txt = out_txt[:s] + seg.replace(f'= {old};', f'= {new};') + out_txt[e:]
            open(path, 'w').write(out_txt)
            print(f'{fname}: rewrote {len(edits)} constants')
    print(f'checked {checked}, skipped {skipped}, mismatches {bad}', file=sys.stderr)
    return 1 if bad and mode == 'verify' else 0

sys.exit(main())
