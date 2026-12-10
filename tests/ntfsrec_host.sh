#!/bin/sh
# NTFS recovery (build/host/test_recover) on images of tests/ntfs_image.sh
# (clusters of 4096 and 512 bytes, 4096-byte sectors; long and German
# names, resident, sparse, compressed files, one whose runs need an
# attribute list), each copy damaged by tests/ntfsrec_corrupt.py:
#   intact       everything back, byte for byte
#   boot         the boot sector wiped: its backup taken, everything back
#   mft0         $MFT's record 0 wiped: $MFTMirr's taken, everything back
#   mftall       record 0 in both wiped: the records searched for,
#                everything back (and $MFT's $BITMAP, its record gone, as
#                lost clusters)
#   index        the root's index blocks wiped: everything back (the tree
#                comes from the records, not the indexes)
#   parent       the record of "Unterordner mit langem Namen" wiped: its
#                subdirectory under \LOST, with its file
#   bad          a sector of gross.bin unreadable: every file of its size,
#                gross.bin with zeros there, the sector counted
#   chain        gross.bin's record wiped: its clusters, still set in
#                $Bitmap, back as \LOST\FILE00001.CHK
#   deleted      zufall.bin and SUB with A.B deleted: with D under
#                \DELETED byte for byte, the rest as before
#   overwritten  as deleted, zufall.bin's first cluster used again: left
#                out, counted
# The image itself is never written (its checksum is compared).
#   tests/ntfsrec_host.sh [DIR]
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
dir=${1:-$ROOT/build/ntfsrec-host}
rec=$ROOT/build/host/test_recover
make -C "$ROOT" -s build/host/test_recover
fail=0
bad() { echo "FAILED: $case ($sub): $*"; cat "$dir/$case.out"; fail=1; }
run() {   # CASE FLAGS [BAD]: damaged copy recovered into $dir/out
    case=$1
    cp "$base" "$dir/case.img"
    badsec=
    if test "$case" = bad; then badsec=$(python3 -I "$ROOT/tests/ntfsrec_corrupt.py" "$dir/case.img" bad)
    elif test "$case" != intact; then python3 -I "$ROOT/tests/ntfsrec_corrupt.py" "$dir/case.img" "$case"; fi
    sum=$(md5sum < "$dir/case.img")
    rm -rf "$dir/out"; mkdir "$dir/out"
    SECTOR=$sector "$rec" "$dir/case.img" "$dir/out" "$2" $badsec > "$dir/$case.out" 2>&1 || bad "exit $?"
    test "$sum" = "$(md5sum < "$dir/case.img")" || bad "the image was written"
}
same() {   # the tree as in files (minus what is named)
    rm -rf "$dir/want"; cp -r "$files" "$dir/want"
    for x in "$@"; do rm -rf "$dir/want/$x"; done
    diff -r "$dir/want" "$dir/out" > "$dir/$case.diff" 2>&1 || { bad "trees differ"; head "$dir/$case.diff"; }
}
for v in "4096 512" "512 512" "4096 4096"; do
    set -- $v
    cluster=$1 sector=$2
    sub=$dir/c$cluster-s$sector
    sh "$ROOT/tests/ntfs_image.sh" "$sub" 64 "$cluster" "$sector" >/dev/null
    base=$sub/ntfs.img files=$sub/files
    run intact SC; same; grep -q 'failed 0$' "$dir/$case.out" || bad "counts"
    # the image has deleted records of its own (ntfs_image.sh): counted from them
    run intact SCD
    und=$(sed -n 's/.*undeleted \([0-9]*\), overwritten \([0-9]*\)$/\1/p' "$dir/$case.out")
    ovw=$(sed -n 's/.*undeleted \([0-9]*\), overwritten \([0-9]*\)$/\2/p' "$dir/$case.out")
    run boot SC; same; grep -q '^backup NTFS' "$dir/$case.out" || bad "no backup"
    run mft0 SC; same; grep -q '^backup NTFS' "$dir/$case.out" || bad "no backup"
    run mftall SC; rm -rf "$dir/out/LOST"; same; grep -q '^searched NTFS' "$dir/$case.out" || bad "not searched"
    run index SC; same
    run parent SC
    test -d "$dir/out/LOST/Tiefer" || bad "no \\LOST\\Tiefer"
    rm -rf "$dir/out/LOST"; same "Unterordner mit langem Namen"
    grep -q 'lost directories 1,' "$dir/$case.out" || bad "lost count"
    run bad SC
    grep -q 'bad sectors [1-9]' "$dir/$case.out" || bad "bad not counted"
    test "$(stat -c %s "$dir/out/gross.bin")" = 3000000 || bad "gross.bin size"
    rm "$dir/out/gross.bin"; same gross.bin
    run chain SC
    head -c "$(stat -c %s "$files/gross.bin")" "$dir/out/LOST/FILE00001.CHK" | cmp -s - "$files/gross.bin" || bad "no gross.bin in the chain"
    rm -rf "$dir/out/LOST"; same gross.bin
    run deleted SCD
    cmp -s "$dir/out/DELETED/zufall.bin" "$files/zufall.bin" || bad "zufall.bin"
    cmp -s "$dir/out/DELETED/SUB/A.B" "$files/SUB/A.B" || bad "SUB/A.B"
    rm -rf "$dir/out/DELETED"; same zufall.bin SUB
    grep -q "undeleted $((und + 3)), overwritten $ovw\$" "$dir/$case.out" || bad "undeleted count"
    run overwritten SCD
    test ! -e "$dir/out/DELETED/zufall.bin" || bad "overwritten zufall.bin saved"
    grep -q "undeleted $((und + 2)), overwritten $((ovw + 1))\$" "$dir/$case.out" || bad "overwritten count"
done
test $fail = 0 && echo "ntfsrec_host: all cases passed"
exit $fail
