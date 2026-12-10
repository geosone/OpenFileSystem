#!/usr/bin/env python3
"""Compares an NTFS volume of OFORMAT's format (build/host/test_ntfmt) with
one mkntfs made with the same geometry: the boot sector's fields, every
system MFT record and the contents of the system files, with the times,
the serial number, the update sequence numbers and the boot code masked.
  ntfmt_compare.py OURS MKNTFS"""
import mmap, struct, sys

def load(path):
    f = open(path, 'rb')
    d = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    ss = struct.unpack_from('<H', d, 11)[0]
    cb = ss * d[13]
    cpr = struct.unpack('b', d[0x40:0x41])[0]
    rs = cb * cpr if cpr > 0 else 1 << -cpr
    return d, ss, cb, rs

def fix(b):
    o, n = struct.unpack_from('<HH', b, 4)
    b = bytearray(b)
    for i in range(1, n):
        b[i * 512 - 2:i * 512] = b[o + 2 * i:o + 2 * i + 2]
    b[o:o + 2 * n] = bytes(2 * n)       # the update sequence: masked
    return b

def runs(a):
    mo = struct.unpack_from('<H', a, 0x20)[0]
    p, lcn, out = mo, 0, []
    while a[p]:
        h = a[p]; nl = h & 15; nd = h >> 4
        ln = int.from_bytes(a[p + 1:p + 1 + nl], 'little', signed=True)
        if nd:
            lcn += int.from_bytes(a[p + 1 + nl:p + 1 + nl + nd], 'little', signed=True)
            out.append((lcn, ln))
        else:
            out.append((None, ln))
        p += 1 + nl + nd
    return out

def content(v, a):
    d, ss, cb, rs = v
    out = b''
    for lcn, ln in runs(a):
        out += bytes(ln * cb) if lcn is None else d[lcn * cb:(lcn + ln) * cb]
    return out[:struct.unpack_from('<q', a, 0x30)[0]]

def mask_fn(b, o):                      # a $FILE_NAME value at o: its times
    b[o + 8:o + 40] = bytes(32)

def mask_index(b, o, end):              # file name index entries from o
    while o < end:
        ln, kl, fl = struct.unpack_from('<HHH', b, o + 8)
        if fl & 2 or not ln:
            break
        if kl >= 0x42:
            mask_fn(b, o + 16)
        b[o + 16 + kl:o + ln] = bytes(ln - 16 - kl)
        o += ln

def attrs(b):
    p = struct.unpack_from('<H', b, 0x14)[0]
    while True:
        t, l = struct.unpack_from('<II', b, p)
        if t == 0xffffffff:
            return
        yield p, t, l
        p += l

def record(v, no):
    d, ss, cb, rs = v
    mft = struct.unpack_from('<Q', d, 0x30)[0]
    b = fix(d[mft * cb + no * rs:mft * cb + (no + 1) * rs])
    files = {}
    for p, t, l in attrs(b):
        a = b[p:p + l]
        nl = a[9]; no_ = struct.unpack_from('<H', a, 10)[0]
        name = a[no_:no_ + 2 * nl].decode('utf-16-le')
        if a[8]:
            files[(t, name)] = content(v, a)
            # positions may differ only with bad clusters; keep them here
        else:
            vo = struct.unpack_from('<H', a, 0x14)[0]
            vl = struct.unpack_from('<I', a, 0x10)[0]
            b[p + vo + vl:p + l] = bytes(l - vo - vl)    # padding: mkntfs leaves garbage
            if t == 0x10:
                b[p + vo:p + vo + 32] = bytes(32)
            elif t == 0x30:
                mask_fn(b, p + vo)
            elif t == 0x90:
                eo = struct.unpack_from('<I', b, p + vo + 0x10)[0]
                il = struct.unpack_from('<I', b, p + vo + 0x14)[0]
                mask_index(b, p + vo + 0x10 + eo, p + vo + 0x10 + il)
                if name == '$Q':        # the quota entries' change times
                    o = p + vo + 0x10 + eo
                    while not b[o + 12] & 2:
                        b[o + 0x24:o + 0x2C] = bytes(8)
                        o += struct.unpack_from('<H', b, o + 8)[0]
    return bytes(b[:struct.unpack_from('<I', b, 0x18)[0]]), files

def main():
    a, b = load(sys.argv[1]), load(sys.argv[2])
    bad = 0
    def diff(what, x, y):
        nonlocal bad
        if x != y:
            bad += 1
            i = next((i for i in range(min(len(x), len(y))) if x[i] != y[i]), min(len(x), len(y)))
            if isinstance(x, list):
                print('DIFF %s: %s / %s' % (what, x, y))
                return
            print('DIFF %s: %d vs %d bytes, first at %#x: %s / %s' % (what, len(x), len(y), i,
                  bytes(x[i:i + 16]).hex(), bytes(y[i:i + 16]).hex()))
    # the boot sector: geometry and positions, not the code or the serial
    diff('boot sector', a[0][11:0x48], b[0][11:0x48])
    diff('boot signature', a[0][510:512], b[0][510:512])
    diff('backup boot sector', a[0][-a[1]:][11:0x48], b[0][-b[1]:][11:0x48])
    for no in range(27):
        ra, fa = record(a, no)
        rb, fb = record(b, no)
        diff('record %d' % no, ra, rb)
        diff('record %d attributes' % no, sorted(fa), sorted(fb))
        for k in fa:
            if k not in fb:
                continue
            x, y = fa[k], fb[k]
            if k == (0x80, '') and no == 7:          # $Boot: the fields only
                x, y = x[11:0x48] + x[0x200:], y[11:0x48] + y[0x200:]
                diff('$Boot', x[:0x3D], y[:0x3D])
                continue
            if k == (0xa0, '$I30'):
                x, y = fix(x[:4096]), fix(y[:4096])
                mask_index(x, 0x18 + struct.unpack_from('<I', x, 0x18)[0], 0x18 + struct.unpack_from('<I', x, 0x1C)[0])
                mask_index(y, 0x18 + struct.unpack_from('<I', y, 0x18)[0], 0x18 + struct.unpack_from('<I', y, 0x1C)[0])
            if no in (0, 1) and k == (0x80, ''):     # the MFT itself: compared record by record
                continue
            diff('record %d %#x:%s contents' % (no, k[0], k[1]), x, y)
    print('%d differences' % bad)
    return 1 if bad else 0

sys.exit(main())
