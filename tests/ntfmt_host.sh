#!/bin/sh
# The NTFS formatting of OFORMAT /FS:NTFS on the host (build/host/test_ntfmt):
# sizes from 1 MiB to 13 GiB (sparse files), clusters of 512 bytes to 64 KiB,
# sectors of 512 and 4096 bytes, BIOS geometry and hidden sectors.  Each
# volume is compared with mkntfs' (tests/ntfmt_compare.py: every system
# record and file, times and serial numbers aside) and checked by
# build/host/test_ntfschk, tests/ntfs_check.py and ntfsfix.  Then bad
# clusters, also where the system files would go, and a format that is
# filled through the Linux NTFS driver and ntfs-3g (tests/ntfs_image.sh
# FORMAT=ntfmt) and checked again.
#   tests/ntfmt_host.sh [DIR]
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
dir=${1:-$ROOT/build/ntfmt-host}
fmt=$ROOT/build/host/test_ntfmt
chk=$ROOT/build/host/test_ntfschk
make -C "$ROOT" -s build/host/test_ntfmt build/host/test_ntfschk
mkdir -p "$dir"
fail=0
check() {   # IMAGE SECTOR WHAT: our check, ntfs_check.py, ntfsfix
    if ! SECTOR=$2 "$chk" "$1" > "$dir/chk.out" || ! grep -q '0 errors, 0 warnings' "$dir/chk.out"; then
        echo "FAILED: check of $3"; cat "$dir/chk.out"; fail=1
    fi
    python3 -I "$ROOT/tests/ntfs_check.py" "$1" > "$dir/py.out" 2>&1 || { echo "FAILED: ntfs_check.py on $3"; cat "$dir/py.out"; fail=1; }
    ntfsfix -n "$1" > "$dir/fix.out" 2>&1 || { echo "FAILED: ntfsfix on $3"; cat "$dir/fix.out"; fail=1; }
}
same() {   # SIZE CLUSTER SECTOR [HIDDEN HEADS SPT [LABEL]]: as mkntfs
    size=$1 cl=$2 ss=$3 hid=${4:-0} heads=${5:-0} spt=${6:-0} label=${7:-}
    what="$size $cl/$ss $hid $heads/$spt"
    rm -f "$dir/ours.img" "$dir/ref.img"
    truncate -s "$size" "$dir/ours.img"; truncate -s "$size" "$dir/ref.img"
    if ! SECTOR=$ss HIDDEN=$hid HEADS=$heads SPT=$spt "$fmt" "$dir/ours.img" "$cl" "$label" > "$dir/fmt.out"; then
        echo "FAILED: format $what"; cat "$dir/fmt.out"; fail=1; return
    fi
    mkntfs -q -F -Q -T -s "$ss" -c "$cl" -p "$hid" -H "$heads" -S "$spt" ${label:+-L "$label"} "$dir/ref.img" > /dev/null 2>&1
    python3 -I "$ROOT/tests/ntfmt_compare.py" "$dir/ours.img" "$dir/ref.img" > "$dir/cmp.out" ||
        { echo "FAILED: $what differs from mkntfs"; cat "$dir/fmt.out" "$dir/cmp.out"; fail=1; }
    check "$dir/ours.img" "$ss" "$what"
}
same 1025K 4096 512
same 2M 512 512 63 16 63 KLEIN
same 3M 1024 512
same 5M 4096 512
same 64M 512 512
same 64M 4096 512 2048 255 63 OPENASPI
same 64M 8192 512
same 64M 65536 512
same 300M 4096 512
same 2G 4096 512 '' '' '' GONWARE
same 13G 4096 512
same 64M 4096 4096 256
same 64M 65536 4096
same 1G 4096 4096
# the smallest buffer gives the same volume
truncate -s 64M "$dir/small.img"
BUF=16 "$fmt" "$dir/small.img" 4096 > /dev/null && truncate -s 64M "$dir/big.img" && "$fmt" "$dir/big.img" 4096 > /dev/null &&
    cmp -s "$dir/small.img" "$dir/big.img" || { echo "FAILED: an 8 KiB buffer"; fail=1; }
BUF=15 "$fmt" "$dir/small.img" 4096 > /dev/null && { echo "FAILED: a buffer below 8 KiB"; fail=1; }
rm -f "$dir/small.img" "$dir/big.img"
# bad clusters: in $BadClus:$Bad and the bitmap, the scattered system files round them
bad() {   # SIZE CLUSTER WANT_RC BAD...
    size=$1 cl=$2 want=$3; shift 3
    rm -f "$dir/bad.img"; truncate -s "$size" "$dir/bad.img"
    rc=0; "$fmt" "$dir/bad.img" "$cl" BAD "$@" > "$dir/fmt.out" || rc=$?
    if test "$rc" != "$want"; then echo "FAILED: format $size with bad $*: rc $rc"; cat "$dir/fmt.out"; fail=1; return; fi
    if test "$rc" != 0; then grep -q 'no room' "$dir/fmt.out" || { echo "FAILED: $size with bad $*"; fail=1; }; return 0; fi
    check "$dir/bad.img" 512 "$size with bad $*"
    python3 -I - "$dir/bad.img" "$@" <<'PY' || { echo "FAILED: bad clusters $* not in \$Bad or \$Bitmap"; fail=1; }
import struct, sys
d = open(sys.argv[1], 'rb').read()
cb = struct.unpack_from('<H', d, 11)[0] * d[13]
mft = struct.unpack_from('<Q', d, 0x30)[0]
def fix(b):
    o, n = struct.unpack_from('<HH', b, 4); b = bytearray(b)
    for i in range(1, n): b[i*512-2:i*512] = b[o+2*i:o+2*i+2]
    return b
def rec(no): return fix(d[mft*cb+no*1024:mft*cb+(no+1)*1024])
def attr(b, t, name):
    p = struct.unpack_from('<H', b, 0x14)[0]
    while struct.unpack_from('<I', b, p)[0] != 0xffffffff:
        l = struct.unpack_from('<I', b, p+4)[0]; a = b[p:p+l]
        if struct.unpack_from('<I', a, 0)[0] == t and a[a[10]:a[10]+2*a[9]].decode('utf-16-le') == name: return a
        p += l
def runs(a):
    p = struct.unpack_from('<H', a, 0x20)[0]; lcn = 0; out = []
    while a[p]:
        nl = a[p] & 15; nd = a[p] >> 4
        ln = int.from_bytes(a[p+1:p+1+nl], 'little', signed=True)
        if nd:
            lcn += int.from_bytes(a[p+1+nl:p+1+nl+nd], 'little', signed=True); out += range(lcn, lcn+ln)
        p += 1 + nl + nd
    return out
want = sorted(set(int(x, 0) for x in sys.argv[2:]))
assert runs(attr(rec(8), 0x80, '$Bad')) == want, runs(attr(rec(8), 0x80, '$Bad'))
bm = attr(rec(6), 0x80, '')
data = b''.join(d[c*cb:(c+1)*cb] for c in runs(bm))
for c in want: assert data[c >> 3] >> (c & 7) & 1, c
PY
}
bad 64M 4096 0 2051 2052 2100 5000 16000
bad 64M 4096 0 2051 2053 2055 2057 2059 2061 2063 2065
bad 64M 512 0 1000 1001 1002 50000 130000
bad 5M 4096 0 40 41 42 43 44 45 46 47 48 49 50 51 52 53 54 55 56 57 58 59 60 61 62 63 64 65 66 67 68 69 70 71 72 73 74 75 76 77 78 79 80 81 82 83 84 85 86 87 88 89 90 91 92 93 94 95 96 97 98 99 100 101 102 103 104 105 106 107 108 109 110 111 112 113 114 115 116 117 118 119 120 121 122 123 124 125 126 127 128 129 130 131 132 133 134 135 136 137 138 139 140 141 142 143 144 145 146 147 148 149 150 151 152 153 154 155 156 157 158 159 160 161 162 163 164 165 166 167 168 169 170 171 172 173 174 175 176 177 178 179 180 181 182 183 184 185 186 187 188 189 190 191 192 193 194 195 196 197 198 199 200
bad 64M 4096 1 5           # in the MFT
bad 64M 4096 1 8195        # in $LogFile
bad 64M 4096 1 0           # the boot sector
bad 64M 4096 1 $(seq 100 2 400)    # too many for $BadClus' record
# volumes too small, clusters too large or not a power of two
truncate -s 1000K "$dir/t.img"; "$fmt" "$dir/t.img" > /dev/null && { echo "FAILED: below 1 MiB"; fail=1; }
truncate -s 64M "$dir/t.img"; "$fmt" "$dir/t.img" 131072 > /dev/null && { echo "FAILED: 128 KiB clusters"; fail=1; }
"$fmt" "$dir/t.img" 3072 > /dev/null && { echo "FAILED: 3 KiB clusters"; fail=1; }
SECTOR=4096 "$fmt" "$dir/t.img" 2048 > /dev/null && { echo "FAILED: clusters below the sector"; fail=1; }
rm -f "$dir/t.img" "$dir/ours.img" "$dir/ref.img" "$dir/bad.img"
# filled by Linux and ntfs-3g, then checked
for v in "4096 512" "512 512" "4096 4096"; do
    set -- $v
    FORMAT=ntfmt sh "$ROOT/tests/ntfs_image.sh" "$dir/fill" 64 "$1" "$2" > /dev/null || { echo "FAILED: Linux fill $v"; fail=1; continue; }
    check "$dir/fill/ntfs.img" "$2" "the Linux fill $v"
    grep -q '0 errors' "$dir/chk.out" || true
done
test "$fail" = 0 && echo "NTFS format host tests passed"
