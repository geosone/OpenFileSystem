#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Damages an NTFS image of tests/ntfs_image.sh in one way, for the check
(tests/ntfschk_host.sh):

  ntfschk_corrupt.py IMAGE CASE

CASE: lost, unmarked, cross, mftbit, seq, size, fname, usa, mirror,
bootbak, dirty, alloc, indx, order.
"""
import os
import struct
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ntfs_check import Vol, rd  # noqa: E402


class W(Vol):
    def __init__(self, path):
        super().__init__(path)
        self.f.close()
        self.f = open(path, "r+b")

    def write(self, off, data):
        self.f.seek(off)
        self.f.write(bytes(data))

    def rec_off(self, no):
        off = no * self.rs
        for vcn, length, lcn in self.mft_runs:
            if vcn * self.cb <= off < (vcn + length) * self.cb:
                return lcn * self.cb + off - vcn * self.cb
        raise ValueError(no)

    def seal(self, b):
        """the update sequence put back over the sector ends"""
        ofs, cnt = rd("<H", b, 4), rd("<H", b, 6)
        usn = b[ofs:ofs + 2]
        for i in range(1, cnt):
            b[ofs + 2 * i:ofs + 2 * i + 2] = b[i * 512 - 2:i * 512]
            b[i * 512 - 2:i * 512] = usn
        return b

    def rec(self, no):
        return self.fixup(self.record(no))

    def put_rec(self, no, b):
        b = self.seal(b)
        self.write(self.rec_off(no), b)
        n = 4 if self.cb <= 4 * self.rs else self.cb // self.rs
        if no < n:                      # $MFTMirr too, as Windows keeps it
            self.write(self.mirr_lcn * self.cb + no * self.rs, b)

    def attr_off(self, b, typ, name=b""):
        p = rd("<H", b, 0x14)
        while rd("<I", b, p) != 0xFFFFFFFF:
            n = b[p + 9]
            if rd("<I", b, p) == typ and bytes(b[p + rd("<H", b, p + 10):][:2 * n]) == name:
                return p
            p += rd("<I", b, p + 4)
        raise KeyError(typ)

    def find(self, name, parent=5):
        """the record of name in directory parent"""
        want = name.encode("utf-16-le")
        for no in range(16, self.mft_size // self.rs):
            b = self.record(no)
            if b[:4] != b"FILE" or not rd("<H", b, 0x16) & 1:
                continue
            b = self.fixup(b)
            for t, a in self.attrs(b):
                if t == 0x30:
                    v = a[rd("<H", a, 0x14):]
                    if rd("<Q", v, 0) & 0xFFFFFFFFFFFF == parent and bytes(v[0x42:0x42 + 2 * v[0x40]]) == want:
                        return no
        raise KeyError(name)

    def data_runs(self, no, typ=0x80, name=b""):
        b = self.rec(no)
        return self.runs(b[self.attr_off(b, typ, name):])

    def byte_of(self, runs, off):
        for vcn, length, lcn in runs:
            if vcn * self.cb <= off < (vcn + length) * self.cb:
                return lcn * self.cb + off - vcn * self.cb
        raise ValueError(off)

    def bitmap_bit(self, c, on):
        o = self.byte_of(self.data_runs(6), c // 8)
        self.f.seek(o)
        x = self.f.read(1)[0]
        x = x | 1 << (c & 7) if on else x & ~(1 << (c & 7))
        self.write(o, [x])

    @staticmethod
    def node_find(b, h, want):
        """the entry of name want in the index node whose header is at h"""
        p, end = h + rd("<I", b, h), h + rd("<I", b, h + 4)
        while p + 16 <= end:
            elen, flags = rd("<H", b, p + 8), rd("<H", b, p + 12)
            if flags & 2:
                return None
            k = p + 16
            if bytes(b[k + 0x42:k + 0x42 + 2 * b[k + 0x40]]) == want:
                return p
            p += elen
        return None

    def index_entry(self, d, name):
        """(disk offset of the index block or None for the root, the block
        fixed up, offset of the entry in it) of name in directory d"""
        want = name.encode("utf-16-le")
        b = self.rec(d)
        i30 = "$I30".encode("utf-16-le")
        p = self.attr_off(b, 0x90, i30)
        e = self.node_find(b, p + rd("<H", b, p + 0x14) + 16, want)
        if e is not None:
            return None, b, e
        a = self.attr_off(b, 0xA0, i30)
        runs, size = self.runs(b[a:]), rd("<Q", b, a + 0x30)
        bm = b[self.attr_off(b, 0xB0, i30):]
        bm = bm[rd("<H", bm, 0x14):]
        for k in range(size // self.isize):
            if not bm[k // 8] >> (k & 7) & 1:
                continue
            o = self.byte_of(runs, k * self.isize)
            ib = self.read(o, self.isize)
            if ib[:4] != b"INDX":
                continue
            ib = self.fixup(ib)
            e = self.node_find(ib, 0x18, want)
            if e is not None:
                return o, ib, e
        raise KeyError(name)

    def put_entry(self, d, where, b):
        if where is None:
            self.put_rec(d, b)
        else:
            self.write(where, self.seal(b))


def main():
    v = W(sys.argv[1])
    case = sys.argv[2]
    if case == "lost":
        v.bitmap_bit(v.clusters - 2, 1)
    elif case == "unmarked":
        v.bitmap_bit(v.data_runs(v.find("gross.bin"))[0][2], 0)
    elif case == "cross":
        no = v.find("zufall.bin")
        target = v.data_runs(v.find("gross.bin"))[0][2]
        b = v.rec(no)
        a = v.attr_off(b, 0x80)
        runs = v.runs(b[a:])
        length = sum(r[1] for r in runs)
        p = a + rd("<H", b, a + 0x20)
        lb = (length.bit_length() + 7) // 8
        tb = (target.bit_length() + 8) // 8      # signed
        new = bytes([tb << 4 | lb]) + length.to_bytes(lb, "little") + target.to_bytes(tb, "little") + b"\0"
        end = a + rd("<I", b, a + 4)
        b[p:end] = (new + bytes(end - p))[:end - p]
        v.put_rec(no, b)
    elif case == "mftbit":
        no = v.find("README.TXT")
        b = v.rec(0)
        a = v.attr_off(b, 0xB0)
        if b[a + 8]:
            o = v.byte_of(v.runs(b[a:]), no // 8)
            v.f.seek(o)
            x = v.f.read(1)[0]
            v.write(o, [x & ~(1 << (no & 7))])
        else:
            q = a + rd("<H", b, a + 0x14) + no // 8
            b[q] &= ~(1 << (no & 7))
            v.put_rec(0, b)
    elif case in ("seq", "size", "order"):
        where, b, e = v.index_entry(5 if case != "order" else v.find("VIELE"),
                                    "README.TXT" if case != "order" else "DATEI1.TXT")
        if case == "seq":
            b[e + 6] ^= 1
        elif case == "size":
            b[e + 16 + 0x30] ^= 0x40
        else:
            b[e + 16 + 0x42] = ord("Z")
        v.put_entry(5 if case != "order" else v.find("VIELE"), where, b)
    elif case == "fname":
        no = v.find("README.TXT")
        b = v.rec(no)
        a = v.attr_off(b, 0x30)
        b[a + rd("<H", b, a + 0x14) + 0x42] = ord("Q")
        v.put_rec(no, b)
    elif case == "usa":
        no = v.find("README.TXT")
        o = v.rec_off(no)
        v.f.seek(o + 510)
        x = v.f.read(2)
        v.write(o + 510, bytes([x[0] ^ 0xFF, x[1]]))
    elif case == "mirror":
        v.write(v.mirr_lcn * v.cb + 0x100, b"\x55")
    elif case == "bootbak":
        v.f.seek(0, 2)
        v.write(rd("<Q", v.read(0, 512), 0x28) * v.bps + 0x50, b"\x01\x02")
    elif case == "dirty":
        b = v.rec(3)
        a = v.attr_off(b, 0x70)
        b[a + rd("<H", b, a + 0x14) + 0x0A] |= 1
        v.put_rec(3, b)
    elif case == "alloc":
        no = v.find("gross.bin")
        b = v.rec(no)
        a = v.attr_off(b, 0x80)
        struct.pack_into("<Q", b, a + 0x28, rd("<Q", b, a + 0x28) + v.cb)
        v.put_rec(no, b)
    elif case == "indx":
        d = v.find("VIELE")
        b = v.rec(d)
        i30 = "$I30".encode("utf-16-le")
        o = v.byte_of(v.runs(b[v.attr_off(b, 0xA0, i30):]), 0)
        v.write(o, b"XNDX")
    else:
        sys.exit("unknown case " + case)


if __name__ == "__main__":
    main()
