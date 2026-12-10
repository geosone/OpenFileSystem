/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef OFS_NTFS_FORMAT_H
#define OFS_NTFS_FORMAT_H
/* NTFS 3.1 formatting for OFORMAT /FS:NTFS.  The volume gets the system
   files of ntfs-3g's mkntfs (GPL-2.0-or-later), which this follows record
   by record: $MFT with its bitmap, $MFTMirr in the middle of the volume,
   $LogFile behind it, $Volume, $AttrDef, the root directory as a large
   index, $Bitmap, $Boot with the backup boot sector in the volume's last
   sector, $BadClus, $Secure, $UpCase and $Extend with $Quota, $ObjId and
   $Reparse.  Clusters of 512 bytes to 64 KiB, sectors of 512 to 4096
   bytes.  The caller reads the medium for bad clusters; they go into
   $BadClus:$Bad and the bitmap, and the system files are placed round
   them. */
#include "ofs/types.h"

#define OFS_NTFMT_MINSECT  2048UL        /* 1 MiB in 512-byte sectors, as mkntfs */
#define OFS_NTFMT_LABEL    32            /* UTF-16 units of the volume label */

struct ofs_ntfmt {
    /* set by the caller */
    ofs_lba sectors;                     /* of the volume */
    ofs_lba hidden;                      /* its first sector on the medium */
    ofs_u32 cluster;                     /* bytes per cluster, 0: 4096 as Windows, larger
                                            when the volume has 2^32 clusters or more */
    ofs_u8 sshift;                       /* bytes per sector as a shift: 9 (512, also 0) to 12 */
    ofs_u16 heads, spt;                  /* BIOS geometry for the boot sector, 0 if none */
    ofs_u64 serial;
    ofs_u64 time;                        /* NTFS time (100 ns since 1601) of the system files */
    ofs_u16 label[OFS_NTFMT_LABEL];      /* UTF-16 */
    ofs_u8 label_len;
    /* by ofs_ntfmt_layout, in clusters unless stated */
    ofs_u8 cshift;                       /* sectors per cluster, as a shift */
    ofs_u32 clusters;
    ofs_u32 rsize;                       /* bytes per MFT record */
    ofs_u32 boot_len, mftbmp_lcn, mft_lcn, mft_len, mft_recs;
    ofs_u32 mirr_lcn, mirr_len, log_lcn, log_len, zone_end;
    ofs_u32 bitmap_len;                  /* bytes of $Bitmap */
};

/* Writes count sectors at lba of the volume (0 = its boot sector). */
typedef int (*ofs_ntfmt_write_fn)(void *dev, ofs_lba lba, unsigned count, const void OFS_FAR *buf);

/* 0, or -1: volume too small or too large, wrong cluster or sector size. */
int ofs_ntfmt_layout(struct ofs_ntfmt *);
/* Writes the file system.  bad: the bad clusters (numbered from the
   volume start), ascending; buf: nbuf sectors (of 1 << sshift bytes), at
   least 8 KiB.  The boot sector is written last.  0, -1 a write error, -2
   the system files do not fit round the bad clusters, -3 buf too small. */
int ofs_ntfmt_write(struct ofs_ntfmt *, ofs_ntfmt_write_fn, void *dev,
                    const ofs_u32 *bad, unsigned nbad, ofs_u8 OFS_FAR *buf, unsigned nbuf);
#endif
