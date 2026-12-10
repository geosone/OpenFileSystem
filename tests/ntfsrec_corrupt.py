#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Damages an NTFS image of tests/ntfs_image.sh in one way, for the
recovery (tests/ntfsrec_host.sh):

  ntfsrec_corrupt.py IMAGE CASE
  ntfsrec_corrupt.py IMAGE del NAME   (NAME in the root deleted, as Windows does)

CASE: boot (the boot sector wiped), mft0 ($MFT's record 0 wiped), mftall
(record 0 in $MFT and $MFTMirr wiped), index (the root's index blocks
wiped), parent (the record of "Unterordner mit langem Namen" wiped),
bad (prints the sector of gross.bin at 64 KiB), chain (gross.bin's
record wiped), deleted (zufall.bin and SUB with A.B deleted as Windows
does: not in use, their bits cleared), overwritten (as deleted, then
zufall.bin's first cluster used again).
"""
import os
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ntfschk_corrupt import W  # noqa: E402
from ntfs_check import rd  # noqa: E402


def wipe_rec(v, no, mirror=False):
    v.write(v.rec_off(no), bytes(v.rs))
    if mirror:
        v.write(v.mirr_lcn * v.cb + no * v.rs, bytes(v.rs))


def delete(v, no):
    b = v.rec(no)
    b[0x16:0x18] = (rd("<H", b, 0x16) & ~1).to_bytes(2, "little")
    for t, a in v.attrs(b):
        if a[8]:
            for vcn, length, lcn in v.runs(a):
                if lcn is not None:
                    for c in range(lcn, lcn + length):
                        v.bitmap_bit(c, False)
    v.put_rec(no, b)


def main():
    v = W(sys.argv[1])
    case = sys.argv[2]
    if case == "boot":
        v.write(0, bytes(v.bps))
    elif case == "mft0":
        v.write(v.mft_lcn * v.cb, bytes(v.rs))
    elif case == "mftall":
        wipe_rec(v, 0, True)
    elif case == "index":
        for vcn, length, lcn in v.data_runs(5, 0xA0, "$I30".encode("utf-16-le")):
            v.write(lcn * v.cb, bytes(length * v.cb))
    elif case == "parent":
        wipe_rec(v, v.find("Unterordner mit langem Namen"))
    elif case == "bad":
        off = v.byte_of(v.data_runs(v.find("gross.bin")), 65536)
        print("%d-%d" % (off // v.bps, (off + 511) // v.bps))
    elif case == "chain":
        wipe_rec(v, v.find("gross.bin"))
    elif case == "del":
        delete(v, v.find(sys.argv[3]))
    elif case in ("deleted", "overwritten"):
        z = v.find("zufall.bin")
        sub = v.find("SUB")
        delete(v, v.find("A.B", sub))
        delete(v, sub)
        delete(v, z)
        if case == "overwritten":
            v.bitmap_bit(v.data_runs(z)[0][2], True)
    else:
        sys.exit("unknown case " + case)


if __name__ == "__main__":
    main()
