#!/bin/sh
# Makes a fragmented NTFS image for the NTFS DEFRAG tests: formatted by
# mkntfs (or FORMAT=ntfmt: build/host/test_ntfmt), filled through ntfs-3g
# (FUSE, no root needed): six files written in turns, a directory with
# enough entries for index blocks that grows in turns with a file (so its
# index is fragmented) and has subdirectories, deleted files that leave
# gaps, small (resident) files, a sparse and a compressed file (both not
# moved), and a named stream.  The files are also kept in DIR/files.
# SECTOR: the volume's bytes per sector.
#   tests/ntdefrag_image.sh DIR [SIZE_MB [CLUSTER [SECTOR]]]   -> DIR/ntfs.img
set -eu
dir=$1; size=${2:-32}; cluster=${3:-4096}; sector=${4:-512}
img=$dir/ntfs.img; files=$dir/files; mnt=$dir/mnt
mkdir -p "$dir" "$mnt"
rm -rf "$files" "$img"
truncate -s "${size}M" "$img"
if test "${FORMAT:-}" = ntfmt; then
    SECTOR=$sector "$(dirname "$0")/../build/host/test_ntfmt" "$img" "$cluster" DEFRAG >/dev/null
else
    mkntfs -q -F -Q -c "$cluster" -s "$sector" -L DEFRAG "$img" >/dev/null 2>&1
fi
ntfs-3g "$img" "$mnt"
trap 'fusermount -u "$mnt" 2>/dev/null || true' EXIT
for i in $(seq 1 12); do
    for f in A.BIN B.BIN "Long name C.dat" D.BIN E.BIN F.BIN; do
        head -c 9000 /dev/urandom >> "$mnt/$f"
        sync "$mnt/$f"
    done
done
mkdir "$mnt/Folder with files"
for i in $(seq 1 120); do
    printf 'file %s\r\n' "$i" > "$mnt/Folder with files/A long file name number $i.txt"
    sync "$mnt/Folder with files"
    head -c 7000 /dev/urandom >> "$mnt/grow.bin"
    sync "$mnt/grow.bin"
    if test "$i" = 10 || test "$i" = 50; then
        mkdir "$mnt/Folder with files/Sub $i"
        printf 'deep\r\n' > "$mnt/Folder with files/Sub $i/deep.txt"
        head -c 20000 /dev/urandom > "$mnt/Folder with files/Sub $i/data.bin"
    fi
    if test "$i" = 40; then
        head -c 30000 /dev/urandom > "$mnt/Folder with files/late.bin"
        sync "$mnt/Folder with files/late.bin"
    fi
done
rm "$mnt/B.BIN" "$mnt/E.BIN"
: > "$mnt/EMPTY.TXT"
printf 'start' > "$mnt/sparse.dat"
truncate -s 200000 "$mnt/sparse.dat"
printf 'end' >> "$mnt/sparse.dat"
mkdir "$mnt/KOMPR"
setfattr -h -v 0x00080000 -n system.ntfs_attrib "$mnt/KOMPR" 2>/dev/null || true
yes 'compressible text ' | head -c 100000 > "$mnt/KOMPR/text.txt"
head -c 50000 /dev/urandom > "$mnt/streams.bin"
head -c 20000 /dev/urandom > "$mnt/streams.bin:second"
head -c 40000 /dev/urandom > "$mnt/last.bin"
sync
rm -rf "$files"; mkdir -p "$files"; cp -r "$mnt/." "$files/"
fusermount -u "$mnt"
trap - EXIT
echo "$img"
