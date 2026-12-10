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
   With a write function it repairs what can be repaired: the bits of
   $Bitmap, of $MFT's $BITMAP and of an index $BITMAP, $MFTMirr and the
   backup boot sector, sizes in index entries and attributes, entries
   naming a record not in use (out of a leaf) or with a wrong sequence
   number, a name without its entry (into a leaf with room), and at last
   the dirty flag.  $LogFile is emptied before the first change, as
   ntfs.c does.  Not repaired: clusters used twice, the order of an index,
   damaged records and index blocks; lost clusters are not freed while a
   record could not be read.  Not on a hibernated volume nor on one of an
   NTFS other than 3.x. */
#include "ofs/ntfs.h"

#define OFS_NTFSCHK_INFO  0
#define OFS_NTFSCHK_WARN  1
#define OFS_NTFSCHK_ERROR 2
#define OFS_NTFSCHK_FIXED 3              /* the message before has been repaired */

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
    ofs_ntfs_write_fn write;             /* 0: report only */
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
    ofs_u32 errors, warnings, fixed;     /* fixed: repairs written */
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
