#ifndef OFS_FAT_RECOVER_H
#define OFS_FAT_RECOVER_H
/* FAT12/16/32, exFAT and NTFS recovery for ORECOVER: the last attempt on a volume the
   check cannot repair.  It never writes to the volume; the files go to the
   caller (another drive).  What it takes:
   - the boot sector, else the FAT32 backup (sector 6), else (when the
     caller gives the volume's size) the geometry searched for: the FATs
     by their first two entries (F8 FF FF ...) and the distance between the
     copies, the clusters by the "." entries of the directories (cluster
     number and sector), FAT12 or FAT16 by the count of clusters, FAT32's
     root at cluster 2;
   - the directory tree from the root: long names (when their checksum
     fits) or 8.3 names, every file with its size;
   - a cluster's FAT entry from the first copy that links it (a cluster or
     the end of a chain), so a FAT that was wiped is replaced by another;
   - a chain that breaks before the file's size is reached (a free, bad or
     wrong entry, a cluster already taken) goes on with the clusters after
     the last one, as UNDELETE guesses; such files are counted in guessed;
   - unreadable sectors as zeros (counted in bad);
   - with OFS_FATREC_SCAN the whole data area searched for the first
     clusters of directories ("." and ".." entries) that the tree did not
     reach; each, with what is below it, goes to \LOST\DIRnnnnn;
   - with OFS_FATREC_CHAINS the chains in the FAT that nothing uses, as
     \LOST\FILEnnnnn.CHK;
   - with OFS_FATREC_DELETED, after the tree, its deleted files
     and directories (E5h) as UNDELETE finds them: the first cluster from
     the entry, then the clusters after it that no FAT copy uses and
     nothing saved has taken; the long name from its parts (their order
     on the disk) and the first character of the 8.3 name by the
     checksum.  They go to \DELETED with their directory's path (mkdir
     must succeed for a directory that is there already); one whose first
     cluster is in use again is left out (overwritten).
   exFAT (ofs_exfatrec_run, src/exfat/exfat_recover.c) the same way: the
   main boot sector, else the backup boot region (sector 12); file entry
   sets whose checksum fits (one that does not is taken when its stream
   and name entries are there, with a warning); NoFatChain files and
   directories as their contiguous clusters; bytes past a file's valid
   data length as zeros.  Its directories have no "." entry, so the scan
   takes the clusters that begin with a whole file entry set of a right
   checksum, those reached from another such directory left out (they come
   with it).  CHAINS also saves the runs of clusters the allocation bitmap
   marks used that nothing reached.  DELETED takes the entry sets whose
   in-use bits a deletion cleared (05h 40h 41h), whole and with a right
   checksum; a deletion leaves the FAT chain and clears the bitmap, so a
   file's clusters are its chain (NoFatChain: the run) while the bitmap
   marks them free, else the free ones after; one whose first cluster the
   bitmap marks used again is left out (overwritten).
   NTFS (ofs_ntfsrec_run, src/ntfs/ntfs_recover.c): the boot sector, else
   its backup at the end of the volume (sectors: the volume's size);
   $MFT from its first record, else from $MFTMirr's, else the volume
   searched for MFT records (their numbers in them, `searched`).  The tree
   comes from every record's $FILE_NAME (its parent directory), not from
   the directory indexes; a file or directory whose directory is gone
   goes to \LOST with its name (counted in lost_dirs).  $DATA over its
   extents (attribute lists), sparse and uninitialized parts as zeros,
   LZNT1-compressed files decompressed; encrypted files are left out;
   system files and $Extend are not saved.  CHAINS saves the runs of
   clusters $Bitmap marks used that no record uses (\LOST\FILEnnnnn.CHK);
   DELETED the records no longer in use (a deletion leaves their
   attributes) to \DELETED with their path, those whose clusters $Bitmap
   marks used again left out (overwritten).  SCAN is not needed: the
   records are all read anyway.  Its work memory: four bytes per MFT
   record, and with CHAINS two bits, with DELETED one bit per cluster; too
   little gives OFS_FATREC_EMEM with need set.
   Paths handed to the caller are relative ("\DIR\FILE", UTF-8); names are
   made safe for FAT (control characters and \/:*?"<>| become _). */
#include "ofs/types.h"

#ifdef __WATCOMC__
#define OFS_FATREC_FAR __far
#else
#define OFS_FATREC_FAR
#endif

#define OFS_FATREC_INFO  0
#define OFS_FATREC_WARN  1
#define OFS_FATREC_ERROR 2

#define OFS_FATREC_OK    0
#define OFS_FATREC_EBAD  (-1)            /* no FAT boot sector, not even the backup */
#define OFS_FATREC_EIO   (-2)            /* the boot sector cannot be read */
#define OFS_FATREC_EMEM  (-3)            /* the work memory is too small */
#define OFS_FATREC_ESTOP (-4)            /* stopped by the caller */

#define OFS_FATREC_SCAN   1              /* search the data area for lost directories */
#define OFS_FATREC_CHAINS 2              /* save the chains nothing uses */
#define OFS_FATREC_DELETED 4             /* save the deleted files too, to \DELETED */

#define OFS_FATREC_MAXSECT 4096

struct ofs_fatrec {
    /* set by the caller */
    int (*read)(void *dev, ofs_lba lba, void OFS_FATREC_FAR *buf);    /* one sector */
    void *dev;
    ofs_lba start;                       /* first sector of the volume */
    ofs_u32 sectors;                     /* its size in sectors (0: unknown): with it a
                                            FAT volume without a boot sector is searched
                                            for (ofs_fatrec_run) */
    unsigned sector_size;                /* for that search (0: 512) */
    const ofs_u16 *cp;                   /* Unicode of the OEM characters 80h-FFh; 0: '_' */
    int flags;                           /* OFS_FATREC_SCAN, OFS_FATREC_CHAINS */
    /* the target: nonzero from any of them is an error the run counts in
       failed and goes on (a file that could not be made is skipped) */
    int (*mkdir)(void *ctx, const char *path);
    int (*create)(void *ctx, const char *path, ofs_fsize size, ofs_u16 time, ofs_u16 date);
    int (*write)(void *ctx, const void *buf, unsigned len);
    int (*close)(void *ctx);
    void (*msg)(void *ctx, int level, const char *text);
    int (*stop)(void *ctx);              /* nonzero: stop (0: never) */
    /* work memory: two bits per cluster, and 8 bytes per directory found
       by the scan; mem returns byte off, valid up to the end of its block
       (block: a power of two, at least 8) */
    void OFS_FATREC_FAR *(*mem)(void *ctx, ofs_u32 off);
    ofs_u32 memsize, block;
    ofs_u8 *buf;                         /* two sectors of OFS_FATREC_MAXSECT bytes */
    void *ctx;
    /* results */
    unsigned bits;                       /* 12, 16 or 32; 64 for exFAT */
    ofs_u32 clusters, cluster_size;
    ofs_u32 files, dirs, bytes_lo, bytes_hi; /* bytes: saved, 64 bits */
    ofs_u32 guessed;                     /* files whose chain was guessed */
    ofs_u32 bad;                         /* unreadable sectors (zeros) */
    ofs_u32 lost_dirs, lost_chains;      /* found by SCAN, CHAINS */
    ofs_u32 failed;                      /* errors of the target */
    ofs_u32 undeleted;                   /* deleted files and directories saved (DELETED) */
    ofs_u32 overwritten;                 /* deleted ones left out: their first cluster in use again */
    int from_backup;                     /* the boot sector was the backup */
    int texfat;                          /* exFAT with two FATs */
    int searched;                        /* no boot sector: the geometry was searched for
                                            (NTFS: no $MFT, its records searched for) */
    ofs_u32 need;                        /* with OFS_FATREC_EMEM (NTFS): the memory needed */
};

/* 0: done (the results tell); OFS_FATREC_EBAD, _EIO, _EMEM, _ESTOP. */
int ofs_fatrec_run(struct ofs_fatrec *);
/* the same for exFAT; OFS_FATREC_EBAD: no exFAT boot sector */
int ofs_exfatrec_run(struct ofs_fatrec *);
/* the same for NTFS (bits 0); OFS_FATREC_EBAD: no NTFS boot sector, not
   even the backup, or no MFT record found */
int ofs_ntfsrec_run(struct ofs_fatrec *);
#endif
