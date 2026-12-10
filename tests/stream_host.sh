#!/bin/sh
# NTFS named data streams (tests/stream_test.c) on images of mkntfs, 512-
# and 4096-byte sectors: a stream ntfscp wrote is listed and read; streams
# made, grown out of the MFT record, cut back and removed by OpenFileSystem
# are then read back by ntfs-3g (ntfscat -n), the removed one is gone,
# the file's own data unchanged, ntfsfix finds the volume clean and
# tests/ntfs_check.py every cluster accounted for.
set -eu
H=${H:-build/host}
for t in mkntfs ntfscp ntfscat ntfsfix python3; do
	command -v "$t" >/dev/null || { echo "stream_host: SKIP ($t not found)"; exit 0; }
done
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
head -c 3000 /dev/urandom >"$work/a"
head -c 9000 /dev/urandom >"$work/kept"
for ss in 512 4096; do
	img=$work/nt$ss.img
	rm -f "$img"; truncate -s 64M "$img"
	mkntfs -q -F -Q -s "$ss" -L STREAMS "$img" >/dev/null 2>&1
	ntfscp -q -f "$img" "$work/a" A.TXT
	ntfscp -q -f -N kept "$img" "$work/kept" A.TXT
	"$H/test_stream" "$img" "$ss" "$work/kept" "$work"
	ntfscat -f -n neu "$img" A.TXT >"$work/got"
	cmp "$work/got" "$work/neu.bin" || { echo "stream_host $ss: neu differs"; exit 1; }
	ntfscat -f -n kept "$img" A.TXT >"$work/got"
	cmp "$work/got" "$work/kept" || { echo "stream_host $ss: kept differs"; exit 1; }
	ntfscat -f -n zz "$img" D >"$work/got"
	cmp "$work/got" "$work/zz.bin" || { echo "stream_host $ss: zz differs"; exit 1; }
	if ntfscat -f -n Klein "$img" A.TXT >/dev/null 2>&1; then echo "stream_host $ss: Klein still there"; exit 1; fi
	ntfscat -f "$img" A.TXT >"$work/got"
	cmp "$work/got" "$work/a" || { echo "stream_host $ss: A.TXT's data differs"; exit 1; }
	ntfsfix -n "$img" >"$work/fix" 2>&1 || { cat "$work/fix"; echo "stream_host $ss: ntfsfix"; exit 1; }
	python3 tests/ntfs_check.py "$img" >"$work/chk" 2>&1 || { cat "$work/chk"; echo "stream_host $ss: ntfs_check"; exit 1; }
	echo "stream_host $ss: ntfs-3g reads the streams, the volume is clean"
done
