import zipfile,re,sys,xml.etree.ElementTree as ET,collections
ZIP='/tmp/beckhoff-esi/Beckhoff_EtherCAT_XML.zip'
SERIES=re.compile(r'Beckhoff (EJ|EK|EL|ELM|ELX|EM|EP|EPP|EPX|EQ|ER)[^/]*\.xml$')
TPAT=re.compile(rb'<Type\s+ProductCode="#x([0-9a-fA-F]+)"\s+RevisionNo="#x([0-9a-fA-F]+)"')

def num(s):
    if s is None:return 0
    s=str(s).strip()
    try:
        if s.startswith('#x'): return int(s[2:],16)
        return int(s,0)
    except Exception:return 0

def smtype(name):
    n=name.lower()
    if n.startswith('mboxout'): return 1
    if n.startswith('mboxin'): return 2
    if n.startswith('outputs'): return 3
    if n.startswith('inputs'): return 4
    return 0

def dtype(name,bits):
    if not name:
        if bits==1:return 1
        return 0
    n=name.strip().upper()
    fixed={'BOOL':1,'BOOLEAN':1,'SINT':2,'INT':3,'DINT':4,'USINT':5,'BYTE':5,'UINT':6,'WORD':6,'UDINT':7,'DWORD':7,'REAL':8,'LREAL':0x11,'LINT':0x15,'ULINT':0x1b,'OCTET_STRING':0x0a,'VISIBLE_STRING':0x09}
    if n in fixed:return fixed[n]
    m=re.fullmatch(r'BIT([1-8])',n)
    if m:return 0x22+int(m.group(1))
    if bits==1:return 1
    if bits==8:return 5
    if bits==16:return 6
    if bits==32:return 7
    if bits==64:return 0x1b
    return 0

def find_device_start(data,pos):
    while True:
        st=data.find(b'<Device',pos)
        if st<0:return -1
        # Do not match the plural container element <Devices>.
        nxt=data[st+7:st+8]
        if nxt in (b' ',b'\t',b'\r',b'\n',b'>'):return st
        pos=st+1

def parse_dev(block):
    try:d=ET.fromstring(block.decode("latin1"))
    except ET.ParseError:return None
    te=d.find('Type')
    if te is None or not (te.text or '').strip():return None
    product=num(te.get('ProductCode')); rev=num(te.get('RevisionNo'))
    sms=[]
    for sm in d.findall('Sm'):
        nm=(sm.text or '').strip()
        sms.append({'name':nm,'type':smtype(nm),'ctrl':num(sm.get('ControlByte')),'length':num(sm.get('DefaultSize')),'enable':num(sm.get('Enable')) or 0,'start':num(sm.get('StartAddress'))})
    # Alternative default mapping: PDO index -> SM channel
    alt={}
    for am in d.findall("./Info/VendorSpecific/TwinCAT/AlternativeSmMapping"):
        if am.get('Default') not in ('1','true','TRUE'):
            continue
        for sm in am.findall('Sm'):
            ch=num(sm.get('No'))
            for p in sm.findall('Pdo'):
                alt[num(p.text)]=ch
    entries=[]
    smbits=collections.Counter()
    fallback={3:None,4:None}
    for i,s in enumerate(sms):
        if s['type'] in (3,4) and fallback[s['type']] is None:
            fallback[s['type']]=i
    for tx,tag in [(1,'TxPdo'),(0,'RxPdo')]:
        ps=d.findall(tag)
        if not ps:continue
        selected=[]
        if any(p.get('Sm') is not None for p in ps):
            for p in ps:
                if p.get('Sm') is not None:selected.append((p,num(p.get('Sm'))))
        elif alt:
            for p in ps:
                ix=num((p.findtext('Index') or ''))
                if ix in alt:selected.append((p,alt[ix]))
        else:
            # A single fixed mandatory PDO is the only possible default.
            cand=[]
            for p in ps:
                if p.get('Fixed')=='1' and p.get('Mandatory')=='1' and not p.findall('Exclude'):
                    cand.append(p)
            if len(cand)==len(ps) and cand:
                ch=fallback[4 if tx else 3]
                if ch is not None: selected=[(p,ch) for p in cand]
        for p,ch in selected:
            pdo=num(p.findtext('Index'))
            for e in p.findall('Entry'):
                bits=int((e.findtext('BitLen') or '0').strip() or 0)
                if bits<=0:continue
                idx=num(e.findtext('Index'))
                sub=num(e.findtext('SubIndex'))
                nm=(e.findtext('Name') or '').strip()
                ty=dtype(e.findtext('DataType'),bits)
                entries.append({'tx':tx,'sm':ch,'pdo':pdo,'index':idx,'sub':sub,'type':ty,'bits':bits,'name':nm})
                smbits[ch]+=bits
    for i in range(len(sms)):
        if sms[i]['type'] in (3,4):
            need=(smbits[i]+7)//8
            if need>sms[i]['length']:sms[i]['length']=need
    return {'product':product,'rev':rev,'part':(te.text or '').strip(),'sms':sms,'entries':entries}


def cstr(s):
    s=(s or '').encode('utf-8','replace').decode('utf-8','replace')
    return '"' + s.replace('\\','\\\\').replace('"','\\"').replace('\n',' ').replace('\r',' ').replace('\t',' ') + '"'

def load_devices():
    z=zipfile.ZipFile(ZIP)
    names=[n for n in z.namelist() if n.endswith('.xml') and SERIES.match(n)]
    latest={}
    for n in names:
        data=z.read(n)
        for x,r in TPAT.findall(data):
            p=int(x,16); rr=int(r,16)
            latest[p]=max(latest.get(p,-1),rr)
    out={}; skipped=0; parse_failed=[]
    for n in names:
        data=z.read(n)
        try:
            root=ET.fromstring(data.decode('latin1'))
        except ET.ParseError:
            continue
        for dev in root.findall('.//Devices/Device'):
            block=ET.tostring(dev,encoding='latin1')
            m=TPAT.search(block)
            if not m:continue
            p=int(m.group(1),16); r=int(m.group(2),16)
            if r!=latest[p]:
                skipped+=1;continue
            d=parse_dev(block)
            if d:out[p]=d
            else:parse_failed.append(p)
    devices=[out[p] for p in sorted(out)]
    return devices, latest, skipped, parse_failed

def emit(devices, path, cpp_namespace):
    entries=[]
    chunks=[]
    chunks.append('/* Generated from Beckhoff_EtherCAT_XML.zip (ETG/Beckhoff ESI\n'
                  ' * device descriptions) by tools/gen_beckhoff_esi_catalog.py.\n'
                  ' *\n'
                  ' * Contains the default fixed PDO layouts of Beckhoff EJ/EK/EL/EP/ER\n'
                  ' * terminals: sync-manager direction sizes and bit-exact PDO entries.\n'
                  ' * Regenerate only when updating the upstream ESI snapshot.\n'
                  ' *\n'
                  ' * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */\n'
                  '#pragma once\n\n'
                  '#include <cstdint>\n#include <cstring>\n\n'
                  'namespace '+cpp_namespace+' {\n\n'
                  'struct SmDef {\n'
                  '    uint8_t type = 0;   // SII sync-manager type (1/2 mailbox, 3 outputs/RxPDO, 4 inputs/TxPDO)\n'
                  '    uint8_t ctrl = 0;   // control byte from the ESI default SM description\n'
                  '    uint8_t enable = 0;\n'
                  '    uint8_t reserved = 0;\n'
                  '    uint16_t length = 0; // bytes; zero means the direction is not present\n'
                  '};\n\n'
                  'struct EntryDef {\n'
                  '    uint8_t tx;       // 1 = TxPDO/slave input, 0 = RxPDO/slave output\n'
                  '    uint8_t sm;       // positional sync-manager channel\n'
                  '    uint16_t pdo;\n'
                  '    uint16_t index;\n'
                  '    uint8_t subindex;\n'
                  '    uint8_t data_type; // ETG.1000/CiA301 data-type index where representable\n'
                  '    uint8_t bit_length;\n'
                  '    uint8_t reserved;\n'
                  '    const char* name;\n'
                  '};\n\n'
                  'struct DeviceDef {\n'
                  '    uint32_t product_code;\n'
                  '    uint32_t revision;\n'
                  '    const char* part;\n'
                  '    uint8_t sm_count;\n'
                  '    uint8_t mailbox;\n'
                  '    uint16_t first_entry;\n'
                  '    uint16_t entry_count;\n'
                  '    SmDef sm[8];\n'
                  '};\n\n'
                  'inline constexpr EntryDef kEntries[] = {\n')
    flat=[]
    for d in devices:
        d['_first']=len(flat)
        for e in d['entries']:
            flat.append((d,e))
            entries.append('    {%u,%u,0x%04x,0x%04x,%u,%u,%u,0,%s},' % (
                e['tx'],e['sm'],e['pdo'],e['index'],e['sub'],e['type'],e['bits'],cstr(e['name'])))
    chunks.extend(x+'\n' for x in entries)
    chunks.append('};\n\ninline constexpr DeviceDef kDevices[] = {\n')
    for d in devices:
        sms=list(d['sms'][:8])
        smbits=[]
        line_sms=[]
        for i in range(8):
            if i < len(sms):
                s=sms[i]
                line_sms.append('{%u,%u,%u,0,%u}'%(s['type'],s['ctrl'],s['enable'],s['length']))
            else:
                line_sms.append('{0,0,0,0,0}')
        mailbox=any(s['type'] in (1,2) for s in sms)
        chunks.append('    {0x%08x,0x%08x,%s,%u,%u,%u,%u,{%s}},\n' % (
            d['product'],d['rev'],cstr(d['part']),min(len(sms),8),1 if mailbox else 0,
            d['_first'],len(d['entries']),','.join(line_sms)))
    chunks.append('};\n\n'
      'inline constexpr const DeviceDef* findByProduct(uint32_t product) {\n'
      '    for (const auto& d : kDevices)\n'
      '        if (d.product_code == product) return &d;\n'
      '    return nullptr;\n'
      '}\n\n'
      'inline constexpr const DeviceDef* findByPart(const char* part) {\n'
      '    if (!part) return nullptr;\n'
      '    for (const auto& d : kDevices)\n'
      '        if (std::strcmp(d.part, part) == 0) return &d;\n'
      '    return nullptr;\n'
      '}\n\n'
      '} // namespace '+cpp_namespace+'\n')
    with open(path,'w',encoding='utf-8') as f:f.write(''.join(chunks))

def main():
    import argparse
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument('zip',help='Beckhoff_EtherCAT_XML.zip')
    ap.add_argument('output',help='generated C++ header')
    ap.add_argument('--namespace',default='EtherCAT::Beckhoff::Esi',help='C++ namespace for generated tables')
    ns=ap.parse_args()
    global ZIP
    ZIP=ns.zip
    devices,latest,skipped,failed=load_devices()
    emit(devices,ns.output,ns.namespace)
    print('generated %d devices, %d entries; %d older revisions skipped, %d latest revisions unparsed' % (
        len(devices),sum(len(d['entries']) for d in devices),skipped,len(failed)))

if __name__=='__main__':
    main()
