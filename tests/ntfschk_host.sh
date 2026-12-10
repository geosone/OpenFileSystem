#!/bin/sh
# The NTFS check (build/host/test_ntfschk) on images of tests/ntfs_image.sh
# (clusters of 4096 and 512 bytes, 4096-byte sectors) and on copies damaged
# by tests/ntfschk_corrupt.py: each damage must give its message and exit
# code, in one pass and in passes of 100 clusters; tests/ntfs_check.py must
# see the same volumes as clean or damaged.  Then the repair (F): afterwards
# the check and ntfs_check.py find no error, except where a damage is not
# repaired (clusters used twice, a damaged record or index block).
#   tests/ntfschk_host.sh [DIR]
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
dir=${1:-$ROOT/build/ntfschk-host}
chk=$ROOT/build/host/test_ntfschk
make -C "$ROOT" -s build/host/test_ntfschk
fail=0
expect() {   # CASE RC MESSAGE [LEFT]
    cp "$base" "$dir/case.img"
    test "$1" = clean || python3 -I "$ROOT/tests/ntfschk_corrupt.py" "$dir/case.img" "$1"
    for window in 0 100; do
        rc=0
        SECTOR=$sector "$chk" "$dir/case.img" 0 "$window" > "$dir/$1.out" || rc=$?
        if test "$rc" != "$2" || ! grep -q "$3" "$dir/$1.out"; then
            echo "FAILED: $1 ($base, window $window, rc $rc, want $2 and \"$3\")"; cat "$dir/$1.out"; fail=1
        fi
    done
    # the repair (F), in one pass and in passes; afterwards the check and
    # ntfs_check.py find nothing, or what is not repaired (LEFT) stays
    for window in 0 100; do
        cp "$dir/case.img" "$dir/fix.img"
        SECTOR=$sector "$chk" "$dir/fix.img" 0 "$window" F > "$dir/$1.fix" || true
        rc=0; SECTOR=$sector "$chk" "$dir/fix.img" > "$dir/$1.after" || rc=$?
        if test -n "${4:-}"; then
            grep -q "$4" "$dir/$1.after" || { echo "FAILED: $1 ($base, window $window): \"$4\" repaired?"; cat "$dir/$1.fix"; fail=1; }
        elif test "$rc" != 0 || grep -q WARNING "$dir/$1.after" ||
             ! python3 -I "$ROOT/tests/ntfs_check.py" "$dir/fix.img" > "$dir/$1.pyfix" 2>&1; then
            echo "FAILED: $1 ($base, window $window): after the repair"; cat "$dir/$1.fix" "$dir/$1.after" "$dir/$1.pyfix"; fail=1
        fi
    done
    prc=0
    python3 -I "$ROOT/tests/ntfs_check.py" "$dir/case.img" > "$dir/$1.py" 2>&1 || prc=$?
    case $1:$2:$prc in clean:0:0|*:1:1|bootbak:0:*|dirty:0:*) ;; *)
        echo "FAILED: $1 ($base): ntfs_check.py exit $prc, the check $2"; cat "$dir/$1.py"; fail=1 ;;
    esac
}
for v in "4096 512" "512 512" "4096 4096"; do
    set -- $v
    cluster=$1 sector=$2
    sub=$dir/c$cluster-s$sector
    sh "$ROOT/tests/ntfs_image.sh" "$sub" 64 "$cluster" "$sector" >/dev/null
    base=$sub/ntfs.img
    expect clean 0 '0 errors, 0 warnings'
    expect lost 1 'set in \$Bitmap, but used by nothing'
    expect unmarked 1 'used, but free in \$Bitmap'
    expect cross 1 'used twice' 'used twice'
    expect mftbit 1 "bit in \\\$MFT's \\\$BITMAP is off"
    expect seq 1 'with sequence number'
    expect size 1 'has the size'
    expect fname 1 'no entry of directory 5 names'
    expect usa 1 'update sequence is damaged' 'update sequence is damaged'
    expect mirror 1 'MFTMirr is not'
    expect bootbak 0 'WARNING: The backup boot sector differs'
    expect dirty 0 'WARNING: The volume is marked dirty'
    expect alloc 1 'bytes allocated'
    expect indx 1 'is not INDX' 'is not INDX'
    expect order 1 'is not in order'
done
test $fail = 0 && echo "ntfschk_host: all cases passed"
exit $fail
