#!/usr/bin/env python3
"""p9ld - link i386 ELF object files into a Plan 9 (386) a.out executable."""
import struct, sys

PAGE, UTZERO, HDR = 4096, 0x1000, 32
I_MAGIC = (4*11 + 0)*11 + 7
WRITE, ALLOC, EXEC = 1, 2, 4
PROGBITS, SYMTAB, RELA, NOBITS, REL, INIT_ARRAY, GROUP = 1, 2, 4, 8, 9, 14, 17
R_32, R_PC32, R_PLT32 = 1, 2, 4

def die(m): sys.exit('p9ld: ' + m)
def align(n, a): return (n + a - 1) // a * a

class Sec: pass

def cstr(b, o): return b[o:b.index(b'\0', o)].decode()

def load(path, groups):
    b = open(path, 'rb').read()
    if b[:6] != b'\x7fELF\x01\x01' or struct.unpack_from('<HH', b, 16) != (1, 3):
        die(path + ': not an i386 ELF object')
    shoff, = struct.unpack_from('<I', b, 32)
    n, strx = struct.unpack_from('<HH', b, 48)
    secs = []
    for i in range(n):
        s = Sec()
        (nm, s.type, s.flags, _, off, s.size, s.link, s.info, s.align, s.ent) = struct.unpack_from('<10I', b, shoff + 40*i)
        s.nm, s.file, s.addr, s.dead, s.rel = nm, path, None, False, []
        s.data = bytearray(b'' if s.type == NOBITS else b[off:off+s.size])
        s.align = max(1, s.align)
        secs.append(s)
    for s in secs: s.name = cstr(secs[strx].data, s.nm)
    syms = []
    for s in secs:
        if s.type == SYMTAB:
            for o in range(0, s.size, 16):
                nm, val, size, info, _, shn = struct.unpack_from('<IIIBBH', s.data, o)
                syms.append((cstr(secs[s.link].data, nm), val, size, info >> 4, info & 15, shn))
    for s in secs:                       # keep one copy of each inline/template function
        if s.type == GROUP:
            w = struct.unpack('<%dI' % (s.size//4), s.data)
            sig = syms[s.info][0]
            if w[0] & 1 and sig in groups:
                for i in w[1:]: secs[i].dead = True
            groups.add(sig)
    for s in secs:
        if s.type == RELA: die(path + ': unexpected RELA section')
        if s.type == REL: secs[s.info].rel = [struct.unpack_from('<II', s.data, o) for o in range(0, s.size, 8)]
    return secs, syms

def link(out, paths):
    groups, objs = set(), []
    for p in paths: objs.append(load(p, groups))
    live = [s for secs, _ in objs for s in secs if s.flags & ALLOC and not s.dead and s.size]
    text = [s for s in live if s.flags & EXEC]
    init = sorted((s for s in live if s.type == INIT_ARRAY or s.name.startswith('.init_array')), key=lambda s: s.name)
    data = [s for s in live if s not in text and s not in init and s.type != NOBITS]
    bss = [s for s in live if s.type == NOBITS]
    def place(group, a):
        for s in group:
            a = align(a, s.align); s.addr = a; a += s.size
        return a
    tend = place(text, UTZERO + HDR)
    dbase = align(tend, PAGE)
    istart = dbase
    iend = place(init, istart)
    dend = align(place(data, iend), 4)
    bend = place(bss, dend)

    glob = {'__init_array_start': istart, '__init_array_end': iend}
    strong, common = set(), {}
    for secs, syms in objs:
        for name, val, size, bind, typ, shn in syms:
            if bind == 0 or shn == 0 or not name: continue
            if shn == 0xfff2: common[name] = (max(size, common.get(name, (0, 0))[0]), val); continue
            if shn == 0xfff1: addr = val
            elif secs[shn].addr is None: continue
            else: addr = secs[shn].addr + val
            if bind == 1:
                if name in strong: die('%s defined twice' % name)
                strong.add(name); glob[name] = addr
            else: glob.setdefault(name, addr)
    for name, (size, al) in common.items():
        if name not in glob:
            bend = align(bend, max(1, al)); glob[name] = bend; bend += size
    glob['end'] = bend = align(bend, 4)

    missing = set()
    for secs, syms in objs:
        for s in secs:
            if s.addr is None or s.type == NOBITS: continue
            for off, info in s.rel:
                name, val, size, bind, typ, shn = syms[info >> 8]
                if bind == 0:
                    if secs[shn].addr is None: die('%s: reference to dropped section %s' % (s.file, secs[shn].name))
                    v = secs[shn].addr + val
                elif name in glob: v = glob[name]
                elif bind == 2: v = 0
                else: missing.add(name); continue
                add, = struct.unpack_from('<i', s.data, off)
                t = info & 255
                if t == R_32: v += add
                elif t in (R_PC32, R_PLT32): v += add - (s.addr + off)
                else: die('%s: relocation type %d not supported' % (s.file, t))
                struct.pack_into('<I', s.data, off, v & 0xffffffff)
    if missing: die('undefined: ' + ', '.join(sorted(missing)))
    if '_start' not in glob: die('no _start')

    tseg, dseg = bytearray(tend - UTZERO - HDR), bytearray(dend - dbase)
    for s in text: tseg[s.addr-UTZERO-HDR:s.addr-UTZERO-HDR+s.size] = s.data
    for s in init + data: dseg[s.addr-dbase:s.addr-dbase+s.size] = s.data
    # symbol table (sorted text/data symbols) so Plan 9's acid and nm understand it
    tab = bytearray()
    for name, a in sorted(glob.items(), key=lambda x: x[1]):
        c = 'T' if a < dbase else 'D' if a < dend else 'B'
        tab += struct.pack('>I', a) + bytes([ord(c) | 0x80]) + name.encode() + b'\0'
    with open(out, 'wb') as f:
        f.write(struct.pack('>8I', I_MAGIC, len(tseg), len(dseg), bend - dend, len(tab), glob['_start'], 0, 0))
        f.write(tseg); f.write(dseg); f.write(tab)
    return len(tseg), len(dseg), bend - dend

if __name__ == '__main__':
    if len(sys.argv) < 3: die('usage: p9ld.py out obj ...')
    print('text %d  data %d  bss %d' % link(sys.argv[1], sys.argv[2:]))
