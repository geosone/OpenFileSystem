/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef OFS_VOL_H
#define OFS_VOL_H
/* One interface for every file system of OpenFileSystem (docs/DESIGN.md):
   a host gives its sector access once (struct ofs_host); ofs_mount finds
   the file system of a volume; files and directories are struct ofs_node,
   the same for FAT, exFAT and NTFS.  The frontends (FUSE, the DOS
   redirector, GonWare's volume layer) use only this, never a core.

   Which cores go in: OFS_NO_FAT, OFS_NO_EXFAT, OFS_NO_NTFS, OFS_NO_ISO, OFS_NO_UDF (all are in by
   default); OFS_READONLY leaves every write path out.  Calls on one volume
   come one at a time (the host serialises them). */
#include "ofs/types.h"
#include "ofs/codepage.h"
#ifndef OFS_NO_FAT
#include "ofs/fat.h"
#endif
#ifndef OFS_NO_EXFAT
#include "ofs/exfat.h"
#endif
#ifndef OFS_NO_NTFS
#include "ofs/ntfs.h"
#endif
#ifndef OFS_NO_ISO
#include "ofs/iso9660.h"
#endif
#ifndef OFS_NO_UDF
#include "ofs/udf.h"
#endif

/* results: the cores' own values where they agree, and more */
#define OFS_OK        0
#define OFS_END       1     /* end of a directory */
#define OFS_EIO      -1     /* a sector could not be read or written */
#define OFS_EBAD     -2     /* not a known file system, or damaged */
#define OFS_ESIZE    -3     /* sector, record or cluster size not supported */
#define OFS_EFULL    -4     /* no free space (or a file too large for it) */
#define OFS_EWRITE   -5     /* a sector write failed */
#define OFS_EEXIST   -6     /* the name exists */
#define OFS_ENAME    -7     /* not a valid name */
#define OFS_ENOENT  -20     /* no such name */
#define OFS_ENOTDIR -21
#define OFS_EISDIR  -22
#define OFS_EROFS   -23     /* the volume is read-only (or the file system) */
#define OFS_ENOTSUP -24     /* not supported (an encrypted NTFS file ...) */
#define OFS_ENOTEMPTY -25
#define OFS_ENOATTR -26     /* no such extended attribute */
#define OFS_ERANGE  -27     /* a buffer too small for it */

/* attributes as DOS has them (every core uses these values) */
#define OFS_ATTR_RDONLY 0x01
#define OFS_ATTR_HIDDEN 0x02
#define OFS_ATTR_SYSTEM 0x04
#define OFS_ATTR_DIR    0x10
#define OFS_ATTR_ARCH   0x20

/* what a mounted volume can do: write into files; and with it change their
   sizes; create, remove and rename names (else OFS_ENOTSUP).  NTFS has
   all three (stages 1, 2a, 2b and 2c). */
#define OFS_CAP_WRITE  0x01
#define OFS_CAP_RESIZE 0x02
#define OFS_CAP_CREATE 0x04

/* The host: sector access and the clock. */
typedef int (*ofs_read_fn)(void *dev, ofs_lba lba, void OFS_FAR *buf);
typedef int (*ofs_write_fn)(void *dev, ofs_lba lba, const void OFS_FAR *buf);
struct ofs_host {
    ofs_read_fn read;             /* one sector at lba of the device: 0 or not */
    ofs_write_fn write;           /* NULL: the volume stays read-only */
    /* the local time as DOS keeps it, for new entries; NULL: 0 */
    void (*now)(void *dev, ofs_u16 *time, ofs_u16 *date);
    ofs_s16 tz;                   /* minutes east of UTC (NTFS keeps UTC) */
    ofs_u8 sshift;                /* the device's sector size, a shift; 0: 512 */
};

/* the buffer a volume needs (the largest of the cores built in) */
#if !defined(OFS_NO_UDF)
#define OFS_VOL_BUF OFS_UDF_BUF   /* 16 KiB, more than NTFS's */
#elif !defined(OFS_NO_NTFS)
#define OFS_VOL_BUF OFS_NTFS_BUF
#else
#define OFS_VOL_BUF 4096          /* also ISO 9660's OFS_ISO_BUF */
#endif

struct ofs_fs;

struct ofs_vol {
    const struct ofs_fs *fs;
    const char *type;             /* "FAT12", "FAT16", "FAT32", "exFAT", "NTFS", "ISO9660", "UDF" */
    struct ofs_host host;
    void *dev;
    ofs_u8 caps;                  /* OFS_CAP_* */
    ofs_u8 dirty;                 /* not cleanly unmounted (seen at mount) */
    char label[34];               /* UTF-8 */
    union {
#ifndef OFS_NO_FAT
        struct ofs_fat fat;
#endif
#ifndef OFS_NO_EXFAT
        struct ofs_exfat ex;
#endif
#ifndef OFS_NO_NTFS
        struct ofs_ntfs ntfs;
#endif
#ifndef OFS_NO_ISO
        struct ofs_iso iso;
#endif
#ifndef OFS_NO_UDF
        struct ofs_udf udf;
#endif
        ofs_u8 none;
    } u;
};

/* A file or directory. */
struct ofs_node {
    ofs_u8 dir;                   /* a directory */
    ofs_u8 attr;                  /* OFS_ATTR_* */
    ofs_fsize size;
    union {
#ifndef OFS_NO_FAT
        struct { struct ofs_fat_file f; struct ofs_fat_where w; } fat;
#endif
#ifndef OFS_NO_EXFAT
        struct { struct ofs_exfat_file f; struct ofs_exfat_where w; } ex;
#endif
#ifndef OFS_NO_NTFS
        struct ofs_ntfs_file ntfs;
#endif
#ifndef OFS_NO_ISO
        struct ofs_iso_file iso;
#endif
#ifndef OFS_NO_UDF
        struct ofs_udf_file udf;
#endif
        ofs_u8 none;
    } u;
};

/* A directory entry: its name, what it is, and the node to open it. */
struct ofs_dirent {
    ofs_u8 name_len;
    ofs_u16 name[255];            /* UTF-16 */
    ofs_u8 attr;
    ofs_u8 eas;                   /* FAT32, exFAT: FAT32.IFS's EA mark (40h, 80h) */
    ofs_u16 time, date;           /* last written, local DOS form */
    ofs_u16 ctime, cdate;         /* created (FAT, exFAT, NTFS), ctime_cs its 10 ms units */
    ofs_u8 ctime_cs;
    ofs_u16 atime, adate;         /* last accessed (FAT: the date only, atime 0) */
                                  /* a date 0: not kept (ISO 9660, UDF) */
    struct ofs_node node;
};

/* sector0 is the first sector of a volume (ofs_probe: 1 when a core with
   a boot sector knows it; ISO 9660 and UDF have none, ofs_mount tries them last); buf OFS_VOL_BUF bytes the host
   keeps for the volume; cp the code page of the 8.3 names.  The volume is
   writable when host->write is set and the file system can write (it is
   read-only, OFS_CAP_WRITE clear, otherwise). */
int ofs_probe(const ofs_u8 OFS_FAR *sector0);
int ofs_mount(struct ofs_vol *, const struct ofs_host *, void *dev, ofs_lba start,
              const struct ofs_cp *cp, ofs_u8 *buf);
int ofs_root(struct ofs_vol *, struct ofs_node *);
/* The next entry of dir from *pos (0: the first); OFS_END at the end. */
int ofs_next(struct ofs_vol *, struct ofs_node *dir, ofs_u32 *pos, struct ofs_dirent *);
/* The entry of a name (UTF-16), compared as the file system does
   (case-insensitive). */
int ofs_lookup(struct ofs_vol *, struct ofs_node *dir, const ofs_u16 *name, unsigned len,
               struct ofs_dirent *);
/* Reads up to len bytes at off; *done what was read (less at the end). */
int ofs_read(struct ofs_vol *, struct ofs_node *, ofs_fsize off, void OFS_FAR *buf,
             ofs_u32 len, ofs_u32 *done);
/* free clusters and the bytes of one */
/* the device sector (counted from the device's start, the host's lba)
   that holds byte off of a file -- off a multiple of the device's sector
   size, below the file's size: for writing a block of a file straight to
   the device, past every cache (GonWare's MSAP block); OFS_ERANGE past
   the end or not aligned, OFS_ENOTSUP where the data has no sectors of
   its own (NTFS resident, compressed, a hole; ISO 9660, UDF) */
int ofs_bmap(struct ofs_vol *, struct ofs_node *, ofs_fsize off, ofs_lba *lba);
int ofs_statfs(struct ofs_vol *, ofs_u32 *free_clusters, ofs_u32 *cluster_bytes,
               ofs_u32 *clusters);

#ifndef OFS_READONLY
/* Writing (OFS_EROFS on a read-only volume). */
int ofs_write(struct ofs_vol *, struct ofs_node *, ofs_fsize off, const void OFS_FAR *buf,
              ofs_u32 len);
int ofs_resize(struct ofs_vol *, struct ofs_node *, ofs_fsize size);
/* A new file, or with is_dir a directory, in dir; *out its entry. */
int ofs_create(struct ofs_vol *, struct ofs_node *dir, const ofs_u16 *name, unsigned len,
               int is_dir, struct ofs_dirent *out);
/* Removes the name from dir (a directory must be empty). */
int ofs_remove(struct ofs_vol *, struct ofs_node *dir, const ofs_u16 *name, unsigned len);
/* The name in dir becomes to_name in to (may be dir); to_name must not exist. */
int ofs_rename(struct ofs_vol *, struct ofs_node *dir, const ofs_u16 *name, unsigned len,
               struct ofs_node *to, const ofs_u16 *to_name, unsigned to_len);
/* What is written reaches the disk's structures (the dirty bit cleared). */
int ofs_sync(struct ofs_vol *);
/* The attributes of the entry name in dir: OFS_ATTR_RDONLY, _HIDDEN,
   _SYSTEM, _ARCH as attr has them (the directory bit stays). */
int ofs_setattr(struct ofs_vol *, struct ofs_node *dir, const ofs_u16 *name, unsigned len, ofs_u8 attr);
/* A time of the entry name in dir, as a local DOS time with cs10 10 ms
   units (FAT keeps 2 s and no access time of day, exFAT 10 ms, NTFS
   all). */
#define OFS_TIME_CREATED  0
#define OFS_TIME_MODIFIED 1
#define OFS_TIME_ACCESSED 2
int ofs_settime(struct ofs_vol *, struct ofs_node *dir, const ofs_u16 *name, unsigned len, unsigned which,
                ofs_u16 time, ofs_u16 date, ofs_u8 cs10);
/* Extended attributes of the entry name in dir: OS/2's and Windows NT's
   on FAT12/16 ("EA DATA. SF"), OS/2 FAT32.IFS's on FAT32 and exFAT (a
   hidden "name EA. SF" beside the file, which ofs_next and ofs_lookup do
   not show and ofs_create and ofs_rename refuse as a name; ofs_remove and
   ofs_rename take it along), OFS_ENOTSUP elsewhere for now.  Names are
   1-255 bytes of the code page, compared without case; a file's EAs hold
   at most 65535 bytes together.  On NTFS (Windows NT's $EA) a name of
   length 0 is dir itself (the root has a record too).  ofs_setea: OFS_EA_SET, _CREATE (OFS_EEXIST
   when it is there), _REPLACE (OFS_ENOATTR when not), _REMOVE. */
int ofs_setea(struct ofs_vol *, struct ofs_node *dir, const ofs_u16 *name, unsigned len, const char *ea,
              const void OFS_FAR *val, ofs_u16 vlen, int how);
#endif
#define OFS_EA_SET     0
#define OFS_EA_CREATE  1
#define OFS_EA_REPLACE 2
#define OFS_EA_REMOVE  3
/* Named data streams of the entry name in dir (len 0: dir itself; NTFS's
   alternate data streams, OFS_ENOTSUP elsewhere): ofs_stream_next the name
   (UTF-16, *slen units) of the next one from *pos (0: the first; OFS_END:
   no more); ofs_stream opens one into *out, a node that ofs_read,
   ofs_write and ofs_resize take as a file (OFS_ENOATTR: no such stream;
   with create it is made empty, OFS_EEXIST when it is there);
   ofs_stream_remove removes it.  Names are compared with a-z folded. */
int ofs_stream_next(struct ofs_vol *, struct ofs_node *dir, const ofs_u16 *name, unsigned len, ofs_u32 *pos,
                    ofs_u16 *sname, unsigned *slen);
int ofs_stream(struct ofs_vol *, struct ofs_node *dir, const ofs_u16 *name, unsigned len, const ofs_u16 *sname,
               unsigned slen, int create, struct ofs_node *out);
#ifndef OFS_READONLY
int ofs_stream_remove(struct ofs_vol *, struct ofs_node *dir, const ofs_u16 *name, unsigned len,
                      const ofs_u16 *sname, unsigned slen);
#endif
/* The value's length in *vlen, the value into buf unless size is 0. */
int ofs_getea(struct ofs_vol *, struct ofs_node *dir, const ofs_u16 *name, unsigned len, const char *ea,
              void OFS_FAR *buf, ofs_u16 size, ofs_u16 *vlen);
/* The names, each with a NUL, into buf (size 0: only their length). */
int ofs_listea(struct ofs_vol *, struct ofs_node *dir, const ofs_u16 *name, unsigned len,
               char OFS_FAR *buf, ofs_u16 size, ofs_u16 *total);
#endif
