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
  - string members: the rt uses two constants per string — the data
    offset (member_off + lenwidth) and a *_LEN constant at member_off.
    Scalar constants equal the member offset exactly.
  - constants whose suffix matches no member of the FB (state machine
    ids, vtable slots, sizes) are ignored — verification is opt-in by
    name, so a constant only needs to be correct when it IS a mirror.

lenwidth is 1 today, 2 after the u16 string-ABI migration; it is a
parameter here so the same tool verifies both worlds.
"""
import re, subprocess, sys, glob
from collections import defaultdict

# prefix → builtin FB type, per rt file.  multi-FB files split by prefix.
MAP = {
    'ftp.rs': {'FTPC': 'FB_FtpConn', 'FTC': 'FB_FtpCmd', 'FTX': 'FB_FtpXfer'},
    'smtp.rs': {'SMTP': 'FB_SmtpSend'},
    'http.rs': {'HTTP': 'FB_HttpRequest'},
    'mqtt.rs': {'MQ': 'FB_Mqtt'},
    'modbus.rs': {'MB': 'FB_Modbus'},
    'modbus_rtu.rs': {'MRT': 'FB_ModbusRtu', 'MB': 'FB_ModbusRtu'},
    'socket.rs': {'SO': 'FB_Socket'},
    'serial.rs': {'SER': 'FB_Serial', 'SE': 'FB_Serial'},
    'ads.rs': {'ADS': 'FB_Ads', 'AD': 'FB_Ads'},
    'bacnet.rs': {'BAC': 'FB_Bacnet'},
    'pjlink.rs': {'PJL': 'FB_Pjlink'},
    's7.rs': {'S7C': 'FB_S7Conn', 'S7I': 'FB_S7Io', 'S7': 'FB_S7Conn'},
    's5.rs': {'S5C': 'FB_S5Conn', 'S5I': 'FB_S5Io', 'S5': 'FB_S5Conn'},
    'iec870.rs': {'I70C': 'FB_Iec870Conn', 'I70T': 'FB_Iec870Tx', 'I70R': 'FB_Iec870Rx', 'I70': 'FB_Iec870Conn'},
    'iec61850.rs': {'IEC': 'FB_Iec61850'},
    'io_link.rs': {'IL': 'FB_IoLink'},
    'profinet.rs': {'PN': 'FB_Profinet'},
    'can_open.rs': {'CO': 'FB_CanOpen'},
    'dmx.rs': {'DX': 'FB_Dmx'},
    'en_ocean.rs': {'ENO': 'FB_EnOcean'},
    'genibus.rs': {'GEN': 'FB_Genibus'},
    'mbus.rs': {'MBUS': 'FB_Mbus', 'MB': 'FB_Mbus'},
    'mpbus.rs': {'MPB': 'FB_MPbus'},
    'ocpp.rs': {'OC': 'FB_Ocpp'},
    'ua_client.rs': {'UA': 'FB_UaClient', 'UAV': 'FB_UaClient'},
    'eip.rs': {'EIP': 'FB_Eip'},
    'sacn.rs': {'SRC': 'FB_SacnSource', 'SACN': 'FB_SacnSource'},  # RCV_ constants are not plain member mirrors — pre-existing layout question
    'xml_srv.rs': {'XS': 'FB_XmlSrv'},
}

def load_layouts():
    out = subprocess.run(['./compiler/target/debug/examples/dump_layouts'],
                         capture_output=True, text=True).stdout
    lay = defaultdict(dict)
    for line in out.strip().split('\n'):
        fb, member, off, size, kind = line.split()
        lay[fb][member] = (int(off), int(size), kind)
    return lay

def iter_constants(path):
    txt = open(path).read()
    for m in re.finditer(r'pub\(crate\) const ([A-Z][A-Z0-9]*)_([A-Z0-9_]+): usize = (\d+);', txt):
        yield m, txt

def main():
    mode = sys.argv[1] if len(sys.argv) > 1 else 'verify'
    lenwidth = int(sys.argv[2]) if len(sys.argv) > 2 else 1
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
        for m in re.finditer(r'pub\(crate\) const ([A-Z][A-Z0-9]*)_([A-Z0-9_]+): usize = (\d+);', txt):
            pref, member, val = m.group(1), m.group(2), int(m.group(3))
            fb = fmap.get(pref)
            if not fb or fb not in lay:
                continue
            # _LEN suffix constants: string length byte position
            # interpretation candidates, most specific first:
            #   1. exact member name (DATA_LEN the scalar etc.)
            #   2. len-position of a string member (foo_LEN where foo
            #      is a string, OR a bare constant sitting at member+0)
            #   3. data-position of a string member (member+lenwidth)
            # a constant verifies when ANY interpretation matches; the
            # report names the one used so write can preserve it.
            # exact-match shortcut applies only to scalars — a constant
            # named after a string member is never a plain mirror, it
            # follows the len/data-position conventions below.
            exact = member in lay[fb] and lay[fb][member][2] not in ('str', 'wstr')
            is_len = member.endswith('_LEN') and member not in lay[fb]
            base = member[:-4] if is_len else member
            if not exact and base not in lay[fb]:
                skipped += 1
                continue
            if exact:
                off, size, kind = lay[fb][member]
                checked += 1
                if off != val:
                    # exact-named scalar members must match exactly;
                    # but if a string shares the base name the constant
                    # may really be its len byte — accept that too.
                    stem = member[:-4] if member.endswith('_LEN') else None
                    if stem and stem in lay[fb] and lay[fb][stem][2] in ('str', 'wstr') \
                       and lay[fb][stem][0] == val:
                        continue
                    bad += 1
                    if mode == 'verify':
                        print(f'{fname}:{pref}_{member} = {val}, layout says {off} ({fb}.{member})')
                    else:
                        edits.append((m.span(), val, off, f'{pref}_{member}'))
                continue
            off, size, kind = lay[fb][base]
            # string members appear in two conventions in the rt:
            #   len-position  — constant points at the length byte(s)
            #                   (member+0), data is .add(1) in usage
            #   data-position — constant points at the first char
            #                   (member+lenwidth), with a paired _LEN
            # scalar members mirror the offset exactly.  the type comes
            # from the layout itself — never from naming heuristics.
            expect = off
            if kind in ('str', 'wstr'):
                if is_len:
                    expect = off            # _LEN constants: len position
                elif val == off:
                    expect = off            # len-position convention
                else:
                    expect = off + lenwidth  # data-position convention
            checked += 1
            if expect != val:
                bad += 1
                if mode == 'verify':
                    print(f'{fname}:{pref}_{member} = {val}, layout says {expect} ({fb}.{base})')
                else:
                    edits.append((m.span(), val, expect, f'{pref}_{member}'))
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
