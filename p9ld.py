#!/usr/bin/env python3
"""p9ld - link i386 or arm64 ELF objects and archives into a Plan 9 a.out executable.

usage: p9ld.py [-g] out file.o|file.a ...	(-g keeps the symbol table)"""
import re, struct, sys

def magic(b): return (4*b + 0)*b + 7
class I386:
    machine, utzero, hdr, segalign, magic = 3, 0x1000, 32, 4096, magic(11)
class Arm64:
    machine, utzero, hdr, segalign, magic = 183, 0x10000, 40, 0x10000, 0x8000 | magic(28)
WRITE, ALLOC, EXEC, TLS = 1, 2, 4, 0x400
SYMTAB, RELA, NOBITS, REL, INIT_ARRAY, GROUP = 2, 4, 8, 9, 14, 17
UNDEF, ABS, COMMON = 0, 0xfff1, 0xfff2

def die(m): sys.exit('p9ld: ' + m)
def align(n, a): return (n + a - 1) // a * a
def cstr(b, o): return b[o:b.index(b'\0', o)].decode()

class Sec: pass
class Sym:
    __slots__ = 'name val size bind typ sec obj'.split()

class Obj:
    def __init__(self, path, b, groups):
        machine, = struct.unpack_from('<H', b, 18) if b[:4] == b'\x7fELF' else (0,)
        self.arch = {3: I386, 183: Arm64}.get(machine) or die(path + ': not an i386 or arm64 ELF object')
        big = self.arch is Arm64
        shoff, = struct.unpack_from('<Q' if big else '<I', b, 40 if big else 32)
        n, strx = struct.unpack_from('<HH', b, 60 if big else 48)
        self.path, self.secs, self.syms = path, [], []
        for i in range(n):
            s = Sec()
            s.nm, s.type, s.flags, _, off, s.size, s.link, s.info, s.align, _ = struct.unpack_from('<IIQQQQIIQQ' if big else '<10I', b, shoff + (64 if big else 40)*i)
            s.obj, s.addr, s.dead, s.live, s.rel, s.also = self, None, False, False, [], []
            s.data = bytearray(b'' if s.type == NOBITS else b[off:off+s.size])
            s.align = max(1, s.align)
            self.secs.append(s)
        for s in self.secs: s.name = cstr(self.secs[strx].data, s.nm)
        for s in self.secs:
            if s.type != SYMTAB: continue
            for o in range(0, s.size, 24 if big else 16):
                y = Sym()
                if big: nm, info, _, shn, y.val, y.size = struct.unpack_from('<IBBHQQ', s.data, o)
                else: nm, y.val, y.size, info, _, shn = struct.unpack_from('<IIIBBH', s.data, o)
                y.name, y.bind, y.typ, y.obj = cstr(self.secs[s.link].data, nm), info >> 4, info & 15, self
                y.sec = shn if shn in (UNDEF, ABS, COMMON) else self.secs[shn]
                self.syms.append(y)
        for s in self.secs:              # keep one copy of each inline/template function
            if s.type == GROUP:
                w = struct.unpack('<%dI' % (s.size//4), s.data)
                sig = self.syms[s.info].name
                if w[0] & 1 and sig in groups:
                    for i in w[1:]: self.secs[i].dead = True
                groups.add(sig)
        for s in self.secs:
            if s.type == REL:            # (offset, symbol, type, addend); i386 keeps the addend in place
                self.secs[s.info].rel = [(o, self.syms[i >> 8], i & 255, None) for o, i in struct.iter_unpack('<II', s.data)]
            if s.type == RELA:
                self.secs[s.info].rel = [(o, self.syms[i >> 32], i & 0xffffffff, a) for o, i, a in struct.iter_unpack('<QQq', s.data)]

def archive(path):
    """Return (index of symbol -> member offset, function to read the member there)."""
    b = open(path, 'rb').read()
    def member(o):
        return path + '(' + b[o:o+16].decode().strip().rstrip('/') + ')', b[o+60:o+60+int(b[o+48:o+58])]
    index = member(8)[1]
    n, = struct.unpack_from('>I', index)
    names = index[4+4*n:].split(b'\0')
    return {names[i].decode(): struct.unpack_from('>I', index, 4+4*i)[0] for i in range(n)}, member

def link(out, paths, keepsyms):
    groups, objs, archives, defs, common, wanted = set(), [], [], {}, {}, {}
    def add(path, b):
        o = Obj(path, b, groups)
        objs.append(o)
        if o.arch is not objs[0].arch: die(path + ': built for a different processor')
        for y in o.syms:
            if y.bind == 0 or not y.name: continue
            if y.sec == UNDEF:
                if y.bind == 1: wanted.setdefault(y.name, path)
            elif y.sec == COMMON:
                common[y.name] = max(common.get(y.name, (0, 0)), (y.size, y.val))
            elif y.sec == ABS or not y.sec.dead:
                old = defs.get(y.name)
                if old and old.bind == 1 and y.bind == 1: die('%s defined in both %s and %s' % (y.name, old.obj.path, path))
                if not old or (old.bind != 1 and y.bind == 1): defs[y.name] = y
    for p in paths:
        if p.endswith('.a'): archives.append(archive(p) + (set(),))
        else: add(p, open(p, 'rb').read())
    wanted.setdefault('_start', 'the startup code')
    done = set()
    while todo := [n for n in wanted if n not in done]:
        for n in todo:
            done.add(n)
            if n in defs or n in common: continue
            for index, member, seen in archives:
                if n in index:
                    if index[n] not in seen: seen.add(index[n]); add(*member(index[n]))
                    break
    if common:                           # tentative definitions become one zeroed section each
        for name, (size, al) in common.items():
            if name in defs: continue
            s, y = Sec(), Sym()
            s.name, s.type, s.flags, s.size, s.align, s.data, s.rel, s.also = '.bss', NOBITS, ALLOC, size, max(1, al), b'', [], []
            s.dead = s.live = False; s.addr = None; s.obj = objs[0]
            y.name, y.val, y.size, y.bind, y.typ, y.sec, y.obj = name, 0, size, 1, 1, s, objs[0]
            defs[name] = y

    def target(y): return defs.get(y.name) if y.bind else y

    # Exception tables: split .eh_frame into records, each tied to the function it describes.
    frames = []                          # (section, start, end, CIE start, function)
    for o in objs:
        for s in o.secs:
            if s.name != '.eh_frame' or s.dead: continue
            rel, p = {r[0]: r for r in s.rel}, 0
            cies = {}
            while p + 4 <= s.size:
                n, = struct.unpack_from('<I', s.data, p)
                if not n: break
                e, (cie,) = p + 4 + n, struct.unpack_from('<I', s.data, p+4)
                rs = [r for q, r in rel.items() if p <= q < e]
                if cie == 0: cies[p] = rs
                else:
                    y = target(rel[p+8][1])
                    # a local symbol in a dropped section describes a dropped function
                    if y and isinstance(y.sec, Sec) and not y.sec.dead and rel[p+8][1].sec is y.sec:
                        y.sec.also += rs + cies[p+4-cie]
                        frames.append((s, p, e, p+4-cie, y.sec))
                p = e

    # Keep only what can be reached from the entry point and the global constructors.
    work = [defs['_start'].sec] if '_start' in defs else die('no _start')
    byname = {}
    for o in objs:
        for s in o.secs:
            if not s.flags & ALLOC or s.dead: continue
            if s.flags & TLS: die(o.path + ': thread-local section; compile with -femulated-tls')
            if s.type == INIT_ARRAY or s.name.startswith('.init_array'): work.append(s)
            if re.fullmatch(r'[A-Za-z_]\w*', s.name): byname.setdefault(s.name, []).append(s)
    missing = {}
    special = {'__init_array_start', '__init_array_end', '__eh_frame_start', '__eh_frame_end',
               '__eh_frame_hdr_start', '__eh_frame_hdr_end', 'end'}
    while work:
        s = work.pop()
        if s.live: continue
        s.live = True
        for off, y, t, _ in s.rel + s.also:
            d = target(y)
            if d:
                if isinstance(d.sec, Sec):
                    if d.sec.dead: die('%s: reference to dropped section %s' % (s.obj.path, d.sec.name))
                    if not d.sec.live: work.append(d.sec)
            elif m := re.fullmatch('__(start|stop)_(.*)', y.name): work += byname.get(m[2], [])
            elif y.bind == 1 and y.name not in special: missing.setdefault(y.name, s.obj.path)
    if missing: die('undefined:\n' + '\n'.join('\t%s\t(from %s)' % m for m in sorted(missing.items())))

    # Rebuild .eh_frame with only the live records.
    eh, ehrel, ciepos, fdes = bytearray(), [], {}, []
    def copy(s, p, e):
        at = len(eh)
        eh.extend(s.data[p:e])
        ehrel.extend((r[0]-p+at, *r[1:]) for r in s.rel if p <= r[0] < e)
        return at
    for s, p, e, c, fn in frames:
        if not fn.live: continue
        if (id(s), c) not in ciepos: ciepos[id(s), c] = copy(s, c, c + 4 + struct.unpack_from('<I', s.data, c)[0])
        at = copy(s, p, e)
        struct.pack_into('<I', eh, at+4, at + 4 - ciepos[id(s), c])
        fdes.append((at, fn))

    live = [s for o in objs for s in o.secs if s.live and s.name != '.eh_frame' and s.size]
    def order(s): return s.name if s.name in byname else ''
    def prio(s): return int(s.name[12:]) if s.name[12:].isdigit() else 65536
    text = sorted((s for s in live if s.flags & EXEC), key=order)
    init = sorted((s for s in live if s.type == INIT_ARRAY or s.name.startswith('.init_array')), key=prio)
    data = sorted((s for s in live if not s.flags & EXEC and s not in init and s.type != NOBITS), key=order)
    bss = [s for s in live if s.type == NOBITS]
    def place(group, a):
        for s in group:
            a = align(a, s.align); s.addr = a; a += s.size
        return a
    A = objs[0].arch
    got = {}                             # arm64 reaches some symbols through a table of addresses
    for s in live:
        for _, y, t, _ in s.rel:
            if A is Arm64 and t in (311, 312): got.setdefault(y.name if y.bind else id(y), (len(got), y))
    tstart = A.utzero + A.hdr
    tend = place(text, tstart)
    dbase = align(tend, A.segalign)
    iend = place(init, dbase)
    gotbase = align(iend, 8)
    ehbase = gotbase + 8*len(got)
    hdr = ehbase + len(eh)
    hdrend = hdr + 12 + 8*len(fdes)
    dend = align(place(data, hdrend), 4)
    bend = align(place(bss, dend), 4)
    glob = {'__init_array_start': dbase, '__init_array_end': iend, '__eh_frame_start': ehbase, '__eh_frame_end': hdr,
            '__eh_frame_hdr_start': hdr, '__eh_frame_hdr_end': hdrend, 'end': bend}
    for name, ss in byname.items():
        ss = [s for s in ss if s.addr is not None]
        glob['__start_'+name] = min((s.addr for s in ss), default=0)
        glob['__stop_'+name] = max((s.addr + s.size for s in ss), default=0)

    def value(y):
        d = target(y)
        if d is None: return glob.get(y.name, 0)
        if d.sec == ABS: return d.val
        return d.sec.addr + d.val if d.sec.addr is not None else d.val  # empty sections have no address
    def relocate(buf, base, rels, where):
        for off, y, t, add in rels:
            v, P = value(y), base + off
            if A is I386:
                add, = struct.unpack_from('<i', buf, off)
                if t == 1: v += add
                elif t in (2, 4): v += add - P
                elif t: die('%s: relocation type %d not supported' % (where, t))
                struct.pack_into('<I', buf, off, v & 0xffffffff)
                continue
            if t in (311, 312): v = gotbase + 8*got[y.name if y.bind else id(y)][0]
            v += add
            if t == 257: struct.pack_into('<Q', buf, off, v & (1 << 64) - 1); continue
            if t == 260: struct.pack_into('<Q', buf, off, v - P & (1 << 64) - 1); continue
            if t in (258, 261): struct.pack_into('<I', buf, off, (v if t == 258 else v - P) & 0xffffffff); continue
            ins, = struct.unpack_from('<I', buf, off)
            if t in (275, 276, 311):     # adrp
                n = (v >> 12) - (P >> 12)
                ins |= (n & 3) << 29 | (n >> 2 & 0x7ffff) << 5
            elif t == 274: n = v - P; ins |= (n & 3) << 29 | (n >> 2 & 0x7ffff) << 5
            elif t in (277, 278, 284, 285, 286, 299, 312):
                ins |= (v & 0xfff) >> {277: 0, 278: 0, 284: 1, 285: 2, 286: 3, 299: 4, 312: 3}[t] << 10
            elif t in (282, 283):        # b, bl; a call to a missing weak function does nothing
                n = v - P if v else 4
                if not -1 << 27 <= n < 1 << 27: die(where + ': call too far')
                ins |= n >> 2 & 0x3ffffff
            elif t in (273, 280): ins |= (v - P >> 2 & 0x7ffff) << 5
            elif t == 279: ins |= (v - P >> 2 & 0x3fff) << 5
            elif t: die('%s: relocation type %d not supported' % (where, t))
            struct.pack_into('<I', buf, off, ins)
    for s in text + init + data: relocate(s.data, s.addr, s.rel, s.obj.path)
    relocate(eh, ehbase, ehrel, '.eh_frame')

    # .eh_frame_hdr: a sorted table so throwing an exception needs only a binary search
    rows = sorted((fn.addr, ehbase + at) for at, fn in fdes)
    head = struct.pack('<4BiI', 1, 0x1b, 0x03, 0x3b, ehbase - (hdr+4), len(rows))
    head += b''.join(struct.pack('<ii', f - hdr, at - hdr) for f, at in rows)

    tseg, dseg = bytearray(tend - tstart), bytearray(dend - dbase)
    for s in text: tseg[s.addr-tstart:s.addr-tstart+s.size] = s.data
    for s in init + data: dseg[s.addr-dbase:s.addr-dbase+s.size] = s.data
    for i, y in got.values(): struct.pack_into('<Q', dseg, gotbase - dbase + 8*i, value(y))
    dseg[ehbase-dbase:hdrend-dbase] = eh + head
    tab = bytearray()                    # sorted, for Plan 9's acid and nm
    if keepsyms:
        addrs = {n: y.sec.addr + y.val for n, y in defs.items() if y.sec != ABS and y.sec.addr is not None}
        for name, a in sorted(addrs.items(), key=lambda x: x[1]):
            c = 'T' if a < dbase else 'D' if a < dend else 'B'
            tab += struct.pack('>I' if A is I386 else '>Q', a) + bytes([ord(c) | 0x80]) + name.encode() + b'\0'
    with open(out, 'wb') as f:
        entry = defs['_start'].sec.addr + defs['_start'].val
        f.write(struct.pack('>8I', A.magic, len(tseg), len(dseg), bend - dend, len(tab), entry, 0, 0))
        if A is Arm64: f.write(struct.pack('>Q', entry))
        f.write(tseg); f.write(dseg); f.write(tab)
    return len(tseg), len(dseg), bend - dend

if __name__ == '__main__':
    args = [a for a in sys.argv[1:] if a != '-g']
    if len(args) < 2: die(__doc__)
    print('text %d  data %d  bss %d' % link(args[0], args[1:], '-g' in sys.argv))
