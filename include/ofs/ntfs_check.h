/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef OFS_NTFS_CHECK_H
#define OFS_NTFS_CHECK_H
/* NTFS volume check (stage 3 of NTFS writing; OFSCK, later NTCHK under
   DOS), the structures as ntfs-3g (include/ntfs-3g/layout.h) describes
   them.  It reads the volume itself, independent of ntfs.c, so a damage
   the reader would stumble over is reported, not followed:
   - the boot sector and its backup at the end of the volume;
   - every MFT record: its update sequence, its attributes (lengths,
     runlists inside the volume, sizes: allocated = its clusters,
     initialized <= data <= allocated, the highest VCN, also of an
     attribute in several extension records), its bit in $MFT's $BITMAP;
     $MFTMirr against the first records;
   - every directory's $I30 index: entries in $UpCase order, the child
     blocks (INDX, their VCN, in use by the index $BITMAP, reached once,
     none in use that no entry reaches), each entry's record (in use, the
     sequence number, the $FILE_NAME it repeats, the size of its $DATA);
     and the other way, every $FILE_NAME of a record has its entry;
   - the clusters: each used once, by the records' runs, and $Bitmap
     agreeing (lost: set but used by none; unmarked: used but free).
   The clusters in use are kept in a bit window of the caller; a volume
   with more clusters than the window is checked in several passes.
   Reporting only so far: the repair comes with the next stage. */
#include "ofs/ntfs.h"

#define OFS_NTFSCHK_INFO  0
#define OFS_NTFSCHK_WARN  1
#define OFS_NTFSCHK_ERROR 2

/* the limits of the check's static memory; smaller under DOS, whose small
   model has 64 KB of data in all */
#ifdef __WATCOMC__
#define OFS_NTFSCHK_DOS_LIMITS 1
#endif
#ifndef OFS_NTFSCHK_MAXSECT
#ifdef OFS_NTFSCHK_DOS_LIMITS
#define OFS_NTFSCHK_MAXSECT 512          /* the largest device sector */
#else
#define OFS_NTFSCHK_MAXSECT 4096
#endif
#endif

struct ofs_ntfschk {
    /* set by the caller */
    ofs_ntfs_read_fn read;               /* sectors of the device */
    void *dev;
    ofs_lba start;                       /* first sector of the volume */
    unsigned sshift;                     /* the device's sector size, a shift
                                             (0: 512) */
    const struct ofs_cp *cp;             /* for the names in messages (0: '?'
                                             for what is not ASCII) */
    void (*msg)(void *ctx, int level, const char *text);
    int (*mark)(void *ctx, ofs_u32 bit); /* sets a bit, returns the old one */
    void (*clear)(void *ctx);            /* clears all bits of the window */
    ofs_u32 window;                      /* bits of the window */
    void *ctx;
    /* results */
    ofs_u32 errors, warnings;
    ofs_u32 clusters, cluster_size;      /* of the volume */
    ofs_u32 used, free;                  /* by $Bitmap */
    ofs_u32 lost;                        /* set in $Bitmap, used by nothing */
    ofs_u32 unmarked;                    /* used, but free in $Bitmap */
    ofs_u32 cross;                       /* used twice */
    ofs_u32 records;                     /* MFT records in use */
    ofs_u32 files, dirs;
    ofs_u16 vflags;                      /* $VOLUME_INFORMATION's flags (1: dirty) */
    ofs_u8 major, minor;                 /* its NTFS version */
};

/* 0: checked, the results tell; OFS_NTFS_EBAD: no NTFS boot sector or
   $MFT not readable as such; OFS_NTFS_EIO: the boot sector cannot be
   read; OFS_NTFS_ESIZE: sector, cluster or record size not supported. */
int ofs_ntfschk_run(struct ofs_ntfschk *);
#endif
