/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef OFS_NTFS_DEFRAG_H
#define OFS_NTFS_DEFRAG_H
/* NTFS defragmentation, the counterpart of exfat_defrag.h: a file's data
   (and any other non-resident attribute: a directory's index blocks, named
   streams) moves whole through ofs_ntfs_relocate (ntfs.h), so the order of
   the writes is ntfs.c's: the new clusters marked in $Bitmap, the data
   copied, the record's runlist switched with one sector write, the old
   clusters freed -- a power loss leaves at worst clusters marked that
   nothing uses, which the check (ntfs_check.c) frees again.  Not moved
   (counted in stuck when fragmented): the system files ($MFT, $LogFile,
   $Bitmap ...), attributes of records with an attribute list, compressed
   and sparse ones, and those whose new runlist would change two blocks of
   their record.  The volume must be writable as ofs_ntfs_set_write wants
   it: cleanly unmounted, its $LogFile clean, Windows not hibernated. */
#include "ofs/ntfs.h"
#include "ofs/fat_defrag.h"            /* the modes, results and ofs_defrag_idx */

struct ofs_ntdefrag {
    /* set by the caller */
    ofs_ntfs_read_fn read;
    ofs_ntfs_write_fn write;             /* not used by OFS_DEFRAG_ANALYZE */
    void *dev;
    ofs_lba start;                       /* first sector of the volume */
    unsigned sshift;                     /* the device's sector size (0: 512) */
    const struct ofs_cp *cp;             /* the DOS code page (ofs_ntfs_mount's) */
    int mode;                            /* OFS_DEFRAG_FULL, _FILES, _ANALYZE */
    /* work memory: one bit per cluster and 16 bytes per attribute; mem
       returns byte off, valid up to the end of its block (block: a power
       of two, at least 16) */
    void OFS_DEFRAG_FAR *(*mem)(void *ctx, ofs_u32 off);
    ofs_u32 memsize, block;
    ofs_defrag_idx OFS_DEFRAG_FAR *order; /* maxitems entries, sorted by cluster */
    unsigned maxitems;
    ofs_u8 *buf;                         /* OFS_NTFS_BUF bytes, for ofs_ntfs_mount */
    void (*map)(void *ctx, ofs_u32 clu, ofs_u32 count, int state);   /* 0: no map */
    void (*status)(void *ctx, const char *text);
    int (*stop)(void *ctx);              /* nonzero: stop after the current move */
    void *ctx;
    /* results */
    ofs_u32 clusters, cluster_size, used;
    ofs_u32 files, dirs;                 /* attributes with clusters: data, index */
    ofs_u32 fragmented, fragmented_after;
    ofs_u32 stuck;                       /* fragmented ones that could not be moved */
    ofs_u32 moves, moved;                /* attributes moved, clusters copied */
    ofs_u32 done;                        /* FULL: clusters below done were placed */
};

int ofs_ntdefrag_run(struct ofs_ntdefrag *);
/* after ofs_ntdefrag_run (also during, from the callbacks): cluster in use */
int ofs_ntdefrag_used(ofs_u32 clu);
#endif
