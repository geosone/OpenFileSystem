#!/bin/sh
# NTFS DEFRAG (build/host/test_ntdefrag) on images of
# tests/ntdefrag_image.sh (4 KiB clusters on 512-byte and 4096-byte
# sectors, 512-byte clusters, and one formatted by OFORMAT's
# ntfs_format.c): FULL and FILES must leave no fragmented attribute but
# the stuck ones, the check (test_ntfschk) no error, ntfsfix -n and
# tests/ntfs_check.py neither, and the tree as before (test_ntdefrag T:
# every file's size and CRC-32).  Power loss: FULL stopped after N
# sectors written, for N spread over the whole run; afterwards test_ntfschk
# F must make the volume clean again (at worst clusters marked that
# nothing uses), no file may have changed, and FULL run again must finish
# the work.
#   tests/ntdefrag_host.sh [DIR [STEPS]]
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
dir=${1:-$ROOT/build/ntdefrag-host}
steps=${2:-40}
dfg=$ROOT/build/host/test_ntdefrag
chk=$ROOT/build/host/test_ntfschk
make -C "$ROOT" -s build/host/test_ntdefrag build/host/test_ntfschk build/host/test_ntfmt
mkdir -p "$dir"
fail=0
same() {   # IMAGE WHAT: the tree as before
    "$dfg" "$1" T > "$dir/tree" 2>&1 || true
    cmp -s "$dir/tree" "$base.tree" || { echo "FAILED: $name $2: the tree differs"; diff "$base.tree" "$dir/tree" | head; fail=1; }
}
clean() {   # IMAGE WHAT
    "$chk" "$1" > "$dir/chk" 2>&1 || { echo "FAILED: $name $2: check"; cat "$dir/chk"; fail=1; }
    grep -q '0 errors, 0 warnings' "$dir/chk" || { echo "FAILED: $name $2: warnings"; cat "$dir/chk"; fail=1; }
    ntfsfix -n "$1" > "$dir/fix" 2>&1 || { echo "FAILED: $name $2: ntfsfix"; cat "$dir/fix"; fail=1; }
    python3 -I "$ROOT/tests/ntfs_check.py" "$1" > "$dir/py" 2>&1 || { echo "FAILED: $name $2: ntfs_check.py"; cat "$dir/py"; fail=1; }
}
for name in c4k-s512 c4k-s4096 c512 ntfmt; do
    case $name in
    c4k-s512) geo="16 4096 512"; fmt= ;;
    c4k-s4096) geo="32 4096 4096"; fmt= ;;
    c512) geo="8 512 512"; fmt= ;;
    ntfmt) geo="16 4096 512"; fmt=ntfmt ;;
    esac
    set -- $geo
    export SECTOR=$3
    FORMAT=$fmt sh "$ROOT/tests/ntdefrag_image.sh" "$dir/$name" "$@" >/dev/null
    base=$dir/$name
    cp "$dir/$name/ntfs.img" "$base.img"
    "$dfg" "$base.img" T > "$base.tree"
    "$dfg" "$base.img" A > "$dir/a.out"
    grep -q 'fragmented [1-9]' "$dir/a.out" || { echo "FAILED: $name image not fragmented"; cat "$dir/a.out"; fail=1; }
    for mode in F U; do
        cp "$base.img" "$dir/run.img"
        "$dfg" "$dir/run.img" "$mode" > "$dir/$mode.out" || { echo "FAILED: $name $mode"; cat "$dir/$mode.out"; fail=1; }
        stuck=$(sed -n 's/.*stuck \([0-9]*\);.*/\1/p' "$dir/$mode.out")
        grep -q "after $stuck, stuck" "$dir/$mode.out" || { echo "FAILED: $name $mode: still fragmented"; cat "$dir/$mode.out"; fail=1; }
        grep -q 'moves [1-9]' "$dir/$mode.out" || { echo "FAILED: $name $mode: nothing moved"; cat "$dir/$mode.out"; fail=1; }
        clean "$dir/run.img" "$mode"
        same "$dir/run.img" "$mode"
        "$dfg" "$dir/run.img" "$mode" > "$dir/again.out"
        grep -q 'moves 0,' "$dir/again.out" || test "$mode" = U || { echo "FAILED: $name $mode: moves again"; cat "$dir/again.out"; fail=1; }
    done
    total=$(sed -n 's/.*sectors written \([0-9]*\);.*/\1/p' "$dir/F.out")
    n=1
    while test "$n" -lt "$total"; do
        cp "$base.img" "$dir/cut.img"
        rc=0; "$dfg" "$dir/cut.img" F "$n" > "$dir/cut.out" || rc=$?
        test "$rc" = 3 || { echo "FAILED: $name cut at $n: rc $rc"; cat "$dir/cut.out"; fail=1; }
        "$chk" "$dir/cut.img" 0 0 F > "$dir/cut.fix" || true
        clean "$dir/cut.img" "cut at $n"
        same "$dir/cut.img" "cut at $n"
        "$dfg" "$dir/cut.img" F > "$dir/again.out" || { echo "FAILED: $name again after the cut at $n"; cat "$dir/again.out"; fail=1; }
        grep -q "after $stuck, stuck" "$dir/again.out" || { echo "FAILED: $name again after $n: still fragmented"; cat "$dir/again.out"; fail=1; }
        clean "$dir/cut.img" "again after the cut at $n"
        same "$dir/cut.img" "again after the cut at $n"
        n=$((n + total / steps + 1))
    done
    echo "$name: $(tail -1 "$dir/F.out")"
done
test "$fail" = 0 && echo "NTFS DEFRAG host tests passed"
