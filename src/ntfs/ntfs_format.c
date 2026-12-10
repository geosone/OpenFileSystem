/* SPDX-License-Identifier: GPL-2.0-or-later */
/* NTFS formatting: see include/ofs/ntfs_format.h.  The layout, the system
   records and their attributes follow ntfs-3g's ntfsprogs/mkntfs.c, the
   security descriptors its sd.c and the up-case table libntfs-3g/unistr.c
   (all GPL-2.0-or-later, Copyright Anton Altaparmakov, Szabolcs
   Szakacsits, Jean-Pierre Andre, Erik Sornes and others).  The boot code
   is our own: it only says the disk is not bootable.

   Everything is generated piece by piece into the caller's buffer, so the
   format needs no more memory than that: the MFT records one by one, the
   other files in chunks of their contents mapped to their clusters. */
#include <string.h>
#include "ofs/ntfs_format.h"

#ifdef __WATCOMC__
#define fmemcpy _fmemcpy
#define fmemset _fmemset
#define MAXCHUNK 32768U
#else
#define fmemcpy memcpy
#define fmemset memset
#define MAXCHUNK 1048576U
#endif

typedef ofs_u8 OFS_FAR *bp;

#define ISIZE       4096U               /* bytes per index block */
#define ROOTSD_LEN  4140U               /* the root directory's security descriptor */
#define ATTRDEF_LEN 2560U
#define SDS_LEN     0x400FCUL           /* $Secure:$SDS: 0xFC bytes and their mirror at 256 KiB */
#define UPCASE_LEN  131072UL
#define SPARSE      0xFFFFFFFFUL
#define MAXRUN      8                   /* runs of one system file */
#define NSYS        27                  /* system records, 16 to 23 reserved */

static void wr16(bp p, unsigned v) { p[0] = (ofs_u8)v; p[1] = (ofs_u8)(v >> 8); }
static void wr32(bp p, ofs_u32 v) { wr16(p, (unsigned)(v & 0xFFFF)); wr16(p + 2, (unsigned)(v >> 16)); }
static void wr64(bp p, ofs_u64 v) { wr32(p, (ofs_u32)v); wr32(p + 4, (ofs_u32)(v >> 32)); }
static ofs_u32 rd32(bp p) { return p[0] | (ofs_u32)p[1] << 8 | (ofs_u32)p[2] << 16 | (ofs_u32)p[3] << 24; }

/* bytes per sector: the shift, 9 for a caller that did not set it */
static unsigned sshift_of(const struct ofs_ntfmt *f) { return f->sshift ? f->sshift : 9; }

int ofs_ntfmt_layout(struct ofs_ntfmt *f)
{
    unsigned ss = sshift_of(f);
    ofs_u64 num, vol, log, cl;
    ofs_u32 cb = f->cluster, bps, need;
    if (ss < 9 || ss > 12 || f->label_len > OFS_NTFMT_LABEL || f->sectors < 2) return -1;
    bps = 1UL << ss;
    num = (ofs_u64)f->sectors - 1;      /* the last sector holds the backup boot sector */
    if ((num << ss) < 1048576UL) return -1;
    if (!cb) {                          /* 4096, doubled while the clusters do not fit 32 bits */
        cb = bps > 4096 ? bps : 4096;
        while (((num << ss) / cb) >> 31 >> 1) {
            if (cb >= 65536UL) return -1;
            cb <<= 1;
        }
    }
    if (cb & (cb - 1) || cb < bps || cb > 65536UL) return -1;
    for (f->cshift = 0; (bps << f->cshift) < cb; ++f->cshift) ;
    cl = num >> f->cshift;
    if (cl >> 31 >> 1) return -1;      /* 2^32 clusters or more */
    f->clusters = (ofs_u32)cl;
    f->rsize = bps > 1024 ? bps : 1024;
    f->boot_len = (8192 + cb - 1) / cb;
    f->mftbmp_lcn = f->boot_len;
    f->mft_lcn = f->mftbmp_lcn + 1;
    if (f->mft_lcn * cb < 16384) f->mft_lcn = (16384 + cb - 1) / cb;
    f->mft_recs = (NSYS * f->rsize > cb ? NSYS * f->rsize : cb) / f->rsize;
    f->mft_len = (f->mft_recs * f->rsize + cb - 1) / cb;
    f->zone_end = f->clusters / 8 + f->mft_lcn;
    f->mirr_lcn = (ofs_u32)((num >> 1) >> f->cshift);
    f->mirr_len = (4 * f->rsize + cb - 1) / cb;
    f->log_lcn = f->mirr_lcn + f->mirr_len;
    /* $LogFile as mkntfs sizes it */
    vol = (ofs_u64)f->clusters * cb;
    if (vol < 2048UL * 1024) log = 256UL * 1024;
    else if (vol < 4000000UL) log = 512UL * 1024;
    else if (vol <= 200UL * 1024 * 1024) log = 2048UL * 1024;
    else if (vol >= (ofs_u64)12 << 30) log = 64UL << 20;
    else log = (vol / 200) & ~(ofs_u64)(cb - 1);
    while ((ofs_u64)f->log_lcn + log / cb >= f->clusters) log >>= 1;
    log = (log + cb - 1) & ~(ofs_u64)(cb - 1);
    if (log < 256UL * 1024) return -1;
    f->log_len = (ofs_u32)(log / cb);
    if (f->mft_lcn + f->mft_len > f->mirr_lcn) return -1;
    f->bitmap_len = (ofs_u32)(((cl + 7) / 8 + 7) & ~(ofs_u64)7);
    /* the scattered files must fit into what the fixed ones leave */
    need = (ROOTSD_LEN + cb - 1) / cb + (ISIZE + cb - 1) / cb + (ATTRDEF_LEN + cb - 1) / cb
           + (f->bitmap_len + cb - 1) / cb + (SDS_LEN + cb - 1) / cb + (UPCASE_LEN + cb - 1) / cb;
    if ((ofs_u64)f->mft_lcn + f->mft_len + f->mirr_len + f->log_len + need > f->clusters) return -1;
    return 0;
}

/* ---- the format in progress ---- */

enum { K_BOOT, K_MFTBMP, K_MFT, K_MIRR, K_LOG,     /* fixed */
       K_ROOTSD, K_INDEX, K_ATTRDEF, K_BITMAP, K_SDS, K_UPCASE, NK };   /* scattered, in mkntfs' order */

struct run { ofs_u32 lcn, len; };
static struct run runs[NK][MAXRUN];
static unsigned nrun[NK];
static ofs_u32 fsize[NK];               /* data bytes */
static struct ofs_ntfmt *F;
static const ofs_u32 *bad;
static unsigned nbad, BPS, OVF;
static ofs_u32 CB, zone;
static int attrdef_res;                 /* $AttrDef resident: in records of 4 KiB, as mkntfs */

/* the first bad cluster >= c */
static unsigned bad_from(ofs_u32 c)
{
    unsigned lo = 0, hi = nbad, m;
    while (lo < hi) {
        m = (lo + hi) / 2;
        if (bad[m] < c) lo = m + 1; else hi = m;
    }
    return lo;
}

/* the first free cluster from c on before end, and *len free ones there */
static ofs_u32 next_free(ofs_u32 c, ofs_u32 end, ofs_u32 *len)
{
    unsigned k, i, j, moved;
    ofs_u32 lim;
    do {
        moved = 0;
        for (k = 0; k < NK; ++k)
            for (i = 0; i < nrun[k]; ++i)
                if (c >= runs[k][i].lcn && c - runs[k][i].lcn < runs[k][i].len) {
                    c = runs[k][i].lcn + runs[k][i].len;
                    moved = 1;
                }
        j = bad_from(c);
        if (j < nbad && bad[j] == c) { ++c; moved = 1; }
    } while (moved && c < end);
    if (c >= end) return end;
    lim = end;
    for (k = 0; k < NK; ++k)
        for (i = 0; i < nrun[k]; ++i)
            if (runs[k][i].lcn > c && runs[k][i].lcn < lim) lim = runs[k][i].lcn;
    j = bad_from(c);
    if (j < nbad && bad[j] < lim) lim = bad[j];
    *len = lim - c;
    return c;
}

static int add_run(unsigned k, ofs_u32 lcn, ofs_u32 len)
{
    struct run *r;
    if (nrun[k]) {
        r = &runs[k][nrun[k] - 1];
        if (r->lcn + r->len == lcn) { r->len += len; return 0; }
    }
    if (nrun[k] == MAXRUN) return -1;
    runs[k][nrun[k]].lcn = lcn;
    runs[k][nrun[k]++].len = len;
    return 0;
}

/* mkntfs' allocate_scattered_clusters: first fit from the end of the MFT
   zone, then from half of it, a quarter ... */
static int scatter(unsigned k)
{
    ofs_u32 n = (fsize[k] + CB - 1) / CB, end = F->clusters, c, len, t;
    while (n) {
        for (c = zone; n && c < end; c += t) {
            c = next_free(c, end, &len);
            if (c >= end) break;
            t = len < n ? len : n;
            if (add_run(k, c, t)) return -2;
            n -= t;
        }
        if (!n) break;
        end = zone;
        zone >>= 1;
        if (!zone) return -2;
    }
    return 0;
}

static ofs_u32 clusters_of(unsigned k)
{
    ofs_u32 n = 0;
    unsigned i;
    for (i = 0; i < nrun[k]; ++i) n += runs[k][i].len;
    return n;
}

/* the update sequence array of a record or index block */
static void mst(bp b, unsigned size)
{
    unsigned o = b[4] | b[5] << 8, i;
    wr16(b + o, 1);
    for (i = 1; i <= size / 512; ++i) {
        b[o + 2 * i] = b[i * 512 - 2];
        b[o + 2 * i + 1] = b[i * 512 - 1];
        b[i * 512 - 2] = 1;
        b[i * 512 - 1] = 0;
    }
}

static void utf16(bp p, const char *s) { for (; *s; ++s, p += 2) p[0] = (ofs_u8)*s; }

/* ---- security descriptors (sd.c) ---- */

/* S-1-5-a or S-1-5-a-b */
static unsigned sid(bp p, ofs_u32 a, ofs_u32 b)
{
    p[0] = 1;
    p[1] = (ofs_u8)(b ? 2 : 1);
    p[7] = 5;
    wr32(p + 8, a);
    if (b) wr32(p + 12, b);
    return b ? 16 : 12;
}

/* an access allowed ACE */
static unsigned ace(bp p, unsigned flags, ofs_u32 mask, ofs_u32 a, ofs_u32 b)
{
    unsigned n = 8 + sid(p + 8, a, b);
    p[1] = (ofs_u8)flags;
    wr16(p + 2, n);
    wr32(p + 4, mask);
    return n;
}

#define RD_SD  0x120089UL               /* $AttrDef, $Boot: read */
#define RW_SD  0x12019FUL               /* the other system files */

/* init_system_file_sd: SYSTEM and Administrators; the $SDS copy has
   Administrators as owner, too */
static unsigned sys_sd(bp p, ofs_u32 mask, int sds)
{
    p[0] = 1;
    wr16(p + 2, 0x8004);                /* self-relative, DACL present */
    wr32(p + 4, 0x48);
    wr32(p + 8, sds ? 0x58 : 0x54);
    wr32(p + 16, 0x14);
    p[0x14] = 2;
    wr16(p + 0x16, 0x34);
    wr16(p + 0x18, 2);
    ace(p + 0x1C, 0, mask, 18, 0);
    ace(p + 0x30, 0, mask, 32, 544);
    if (sds) {
        sid(p + 0x48, 32, 544);
        sid(p + 0x58, 32, 544);
        return 0x68;
    }
    sid(p + 0x48, 18, 0);
    sid(p + 0x54, 32, 544);
    return 0x64;
}

/* init_root_sd: the root directory as Windows Vista formats it */
static void root_sd(bp p)
{
    static const struct { ofs_u8 flags; ofs_u32 mask; ofs_u16 a, b; } aces[8] = {
        { 0x00, 0x001F01FFUL, 32, 544 }, { 0x0B, 0x10000000UL, 32, 544 },
        { 0x00, 0x001F01FFUL, 18, 0 },   { 0x0B, 0x10000000UL, 18, 0 },
        { 0x00, 0x001301BFUL, 11, 0 },   { 0x0B, 0xE0010000UL, 11, 0 },
        { 0x00, 0x001200A9UL, 32, 545 }, { 0x0B, 0xA0000000UL, 32, 545 }
    };
    unsigned i, o = 0x1C;
    p[0] = 1;
    wr16(p + 2, 0x8004);
    wr32(p + 4, 0x1014);
    wr32(p + 8, 0x1020);
    wr32(p + 16, 0x14);
    p[0x14] = 2;
    wr16(p + 0x16, 0x1000);
    wr16(p + 0x18, 8);
    for (i = 0; i < 8; ++i) o += ace(p + o, aces[i].flags, aces[i].mask, aces[i].a, aces[i].b);
    sid(p + 0x1014, 18, 0);
    sid(p + 0x1020, 18, 0);
}

/* init_secure_sds: the two descriptors of the system files, ids 0x100 and
   0x101, with their hashes */
static void sds(bp p)
{
    wr32(p, 0xF80312F0UL);
    wr32(p + 4, 0x100);
    wr32(p + 16, 0x7C);
    sys_sd(p + 20, RD_SD, 1);
    p += 0x80;
    wr32(p, 0x00B32451UL);
    wr32(p + 4, 0x101);
    wr32(p + 8, 0x80);
    wr32(p + 16, 0x7C);
    sys_sd(p + 20, RW_SD, 1);
}

/* ---- $AttrDef ---- */

static void attrdef(bp p)
{
    static const struct { const char *name; ofs_u16 type; ofs_u8 flags; ofs_s32 min, max; } d[15] = {
        { "$STANDARD_INFORMATION", 0x10, 0x40, 48, 72 },
        { "$ATTRIBUTE_LIST", 0x20, 0x80, 0, -1 },
        { "$FILE_NAME", 0x30, 0x42, 68, 578 },
        { "$OBJECT_ID", 0x40, 0x40, 0, 256 },
        { "$SECURITY_DESCRIPTOR", 0x50, 0x80, 0, -1 },
        { "$VOLUME_NAME", 0x60, 0x40, 2, 256 },
        { "$VOLUME_INFORMATION", 0x70, 0x40, 12, 12 },
        { "$DATA", 0x80, 0x00, 0, -1 },
        { "$INDEX_ROOT", 0x90, 0x40, 0, -1 },
        { "$INDEX_ALLOCATION", 0xA0, 0x80, 0, -1 },
        { "$BITMAP", 0xB0, 0x80, 0, -1 },
        { "$REPARSE_POINT", 0xC0, 0x80, 0, 16384 },
        { "$EA_INFORMATION", 0xD0, 0x40, 8, 8 },
        { "$EA", 0xE0, 0x00, 0, 65536L },
        { "$LOGGED_UTILITY_STREAM", 0x100, 0x80, 0, 65536L }
    };
    unsigned i;
    for (i = 0; i < 15; ++i, p += 160) {
        utf16(p, d[i].name);
        wr32(p + 0x80, d[i].type);
        wr32(p + 0x8C, d[i].flags);
        wr64(p + 0x90, (ofs_u64)(ofs_s64)d[i].min);
        wr64(p + 0x98, (ofs_u64)(ofs_s64)d[i].max);
    }
}

/* ---- $UpCase (unistr.c, ntfs_upcase_table_build, Windows 7) ---- */

static const ofs_u16 uc_run[][3] = {    /* start, end, add */
    {0x0061, 0x007B,  -32}, {0x0451, 0x045D, -80}, {0x1F70, 0x1F72,  74},
    {0x00E0, 0x00F7,  -32}, {0x045E, 0x0460, -80}, {0x1F72, 0x1F76,  86},
    {0x00F8, 0x00FF,  -32}, {0x0561, 0x0587, -48}, {0x1F76, 0x1F78, 100},
    {0x0256, 0x0258, -205}, {0x1F00, 0x1F08,   8}, {0x1F78, 0x1F7A, 128},
    {0x028A, 0x028C, -217}, {0x1F10, 0x1F16,   8}, {0x1F7A, 0x1F7C, 112},
    {0x03AC, 0x03AD,  -38}, {0x1F20, 0x1F28,   8}, {0x1F7C, 0x1F7E, 126},
    {0x03AD, 0x03B0,  -37}, {0x1F30, 0x1F38,   8}, {0x1FB0, 0x1FB2,   8},
    {0x03B1, 0x03C2,  -32}, {0x1F40, 0x1F46,   8}, {0x1FD0, 0x1FD2,   8},
    {0x03C2, 0x03C3,  -31}, {0x1F51, 0x1F52,   8}, {0x1FE0, 0x1FE2,   8},
    {0x03C3, 0x03CC,  -32}, {0x1F53, 0x1F54,   8}, {0x1FE5, 0x1FE6,   7},
    {0x03CC, 0x03CD,  -64}, {0x1F55, 0x1F56,   8}, {0x2170, 0x2180, -16},
    {0x03CD, 0x03CF,  -63}, {0x1F57, 0x1F58,   8}, {0x24D0, 0x24EA, -26},
    {0x0430, 0x0450,  -32}, {0x1F60, 0x1F68,   8}, {0xFF41, 0xFF5B, -32},
    {0}
};
static const ofs_u16 uc_dup[][2] = {    /* start, end */
    {0x0100, 0x012F}, {0x01A0, 0x01A6}, {0x03E2, 0x03EF}, {0x04CB, 0x04CC},
    {0x0132, 0x0137}, {0x01B3, 0x01B7}, {0x0460, 0x0481}, {0x04D0, 0x04EB},
    {0x0139, 0x0149}, {0x01CD, 0x01DD}, {0x0490, 0x04BF}, {0x04EE, 0x04F5},
    {0x014A, 0x0178}, {0x01DE, 0x01EF}, {0x04BF, 0x04BF}, {0x04F8, 0x04F9},
    {0x0179, 0x017E}, {0x01F4, 0x01F5}, {0x04C1, 0x04C4}, {0x1E00, 0x1E95},
    {0x018B, 0x018B}, {0x01FA, 0x0218}, {0x04C7, 0x04C8}, {0x1EA0, 0x1EF9},
    {0}
};
static const ofs_u16 uc_byte[][2] = {   /* offset, value */
    {0x00FF, 0x0178}, {0x01AD, 0x01AC}, {0x01F3, 0x01F1}, {0x0269, 0x0196},
    {0x0183, 0x0182}, {0x01B0, 0x01AF}, {0x0253, 0x0181}, {0x026F, 0x019C},
    {0x0185, 0x0184}, {0x01B9, 0x01B8}, {0x0254, 0x0186}, {0x0272, 0x019D},
    {0x0188, 0x0187}, {0x01BD, 0x01BC}, {0x0259, 0x018F}, {0x0275, 0x019F},
    {0x018C, 0x018B}, {0x01C6, 0x01C4}, {0x025B, 0x0190}, {0x0283, 0x01A9},
    {0x0192, 0x0191}, {0x01C9, 0x01C7}, {0x0260, 0x0193}, {0x0288, 0x01AE},
    {0x0199, 0x0198}, {0x01CC, 0x01CA}, {0x0263, 0x0194}, {0x0292, 0x01B7},
    {0x01A8, 0x01A7}, {0x01DD, 0x018E}, {0x0268, 0x0197},
    {0}
};
/* the changes of Windows Vista and 7: first, last, add, step */
static const ofs_u16 uc_new[][4] = {
    { 0x37b, 0x37d, 0x82, 1 },      { 0x1f80, 0x1f87, 0x8, 1 },
    { 0x1f90, 0x1f97, 0x8, 1 },     { 0x1fa0, 0x1fa7, 0x8, 1 },
    { 0x2c30, 0x2c5e, -0x30, 1 },   { 0x2d00, 0x2d25, -0x1c60, 1 },
    { 0x2c68, 0x2c6c, -0x1, 2 },    { 0x219, 0x21f, -0x1, 2 },
    { 0x223, 0x233, -0x1, 2 },      { 0x247, 0x24f, -0x1, 2 },
    { 0x3d9, 0x3e1, -0x1, 2 },      { 0x48b, 0x48f, -0x1, 2 },
    { 0x4fb, 0x513, -0x1, 2 },      { 0x2c81, 0x2ce3, -0x1, 2 },
    { 0x3f8, 0x3fb, -0x1, 3 },      { 0x4c6, 0x4ce, -0x1, 4 },
    { 0x23c, 0x242, -0x1, 6 },      { 0x4ed, 0x4f7, -0x1, 10 },
    { 0x450, 0x45d, -0x50, 13 },    { 0x2c61, 0x2c76, -0x1, 21 },
    { 0x1fcc, 0x1ffc, -0x9, 48 },   { 0x180, 0x180, 0xc3, 1 },
    { 0x195, 0x195, 0x61, 1 },      { 0x19a, 0x19a, 0xa3, 1 },
    { 0x19e, 0x19e, 0x82, 1 },      { 0x1bf, 0x1bf, 0x38, 1 },
    { 0x1f9, 0x1f9, -0x1, 1 },      { 0x23a, 0x23a, 0x2a2b, 1 },
    { 0x23e, 0x23e, 0x2a28, 1 },    { 0x26b, 0x26b, 0x29f7, 1 },
    { 0x27d, 0x27d, 0x29e7, 1 },    { 0x280, 0x280, -0xda, 1 },
    { 0x289, 0x289, -0x45, 1 },     { 0x28c, 0x28c, -0x47, 1 },
    { 0x3f2, 0x3f2, 0x7, 1 },       { 0x4cf, 0x4cf, -0xf, 1 },
    { 0x1d7d, 0x1d7d, 0xee6, 1 },   { 0x1fb3, 0x1fb3, 0x9, 1 },
    { 0x214e, 0x214e, -0x1c, 1 },   { 0x2184, 0x2184, -0x1, 1 },
    /* Windows 7 */
    { 0x23a, 0x23e,  0x0, 4 },      { 0x250, 0x250,  0x2a1f, 2 },
    { 0x251, 0x251,  0x2a1c, 2 },   { 0x271, 0x271,  0x29fd, 2 },
    { 0x371, 0x373, -0x1, 2 },      { 0x377, 0x377, -0x1, 2 },
    { 0x3c2, 0x3c2,  0x0, 2 },      { 0x3d7, 0x3d7, -0x8, 2 },
    { 0x515, 0x523, -0x1, 2 },      { 0x1d79, 0x1d79, -0x75fc, 2 },
    { 0x1efb, 0x1eff, -0x1, 2 },    { 0x1fc3, 0x1ff3,  0x9, 48 },
    { 0x1fcc, 0x1ffc,  0x0, 48 },   { 0x2c65, 0x2c65, -0x2a2b, 2 },
    { 0x2c66, 0x2c66, -0x2a28, 2 }, { 0x2c73, 0x2c73, -0x1, 2 },
    { 0xa641, 0xa65f, -0x1, 2 },    { 0xa663, 0xa66d, -0x1, 2 },
    { 0xa681, 0xa697, -0x1, 2 },    { 0xa723, 0xa72f, -0x1, 2 },
    { 0xa733, 0xa76f, -0x1, 2 },    { 0xa77a, 0xa77c, -0x1, 2 },
    { 0xa77f, 0xa787, -0x1, 2 },    { 0xa78c, 0xa78c, -0x1, 2 },
    {0}
};

static ofs_u32 uc_first, uc_n;          /* the entries in the buffer */
static void uc_set(bp b, ofs_u32 i, unsigned v)
{
    if (i >= uc_first && i - uc_first < uc_n) wr16(b + 2 * (unsigned)(i - uc_first), v & 0xFFFF);
}

/* n entries of the up-case table from entry first on */
static void upcase(bp b, ofs_u32 first, ofs_u32 n)
{
    ofs_u32 i;
    unsigned r;
    uc_first = first;
    uc_n = n;
    for (i = 0; i < n; ++i) wr16(b + 2 * (unsigned)i, (unsigned)(first + i));
    for (r = 0; uc_run[r][0]; ++r)
        for (i = uc_run[r][0]; i < uc_run[r][1]; ++i) uc_set(b, i, (unsigned)(i + uc_run[r][2]));
    for (r = 0; uc_dup[r][0]; ++r)
        for (i = uc_dup[r][0]; i < uc_dup[r][1]; i += 2) uc_set(b, i + 1, (unsigned)i);
    for (r = 0; uc_byte[r][0]; ++r) uc_set(b, uc_byte[r][0], uc_byte[r][1]);
    for (r = 0; uc_new[r][0]; ++r)
        for (i = uc_new[r][0]; i <= uc_new[r][1]; i += uc_new[r][3]) uc_set(b, i, (unsigned)(i + uc_new[r][2]));
}

/* ---- MFT records ---- */

static const char *const sysname[NSYS] = {
    "$MFT", "$MFTMirr", "$LogFile", "$Volume", "$AttrDef", ".", "$Bitmap", "$Boot",
    "$BadClus", "$Secure", "$UpCase", "$Extend", 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    "$Quota", "$ObjId", "$Reparse"
};

static unsigned seq_of(ofs_u32 no) { return no == 0 || (no > 23 && no < NSYS) ? 1 : (unsigned)no; }
static ofs_u64 round_cl(ofs_u64 n) { return (n + CB - 1) / CB * CB; }

static bp R, A;                         /* the record being built, its last attribute */
static unsigned P;                      /* where the next attribute goes */

static void rec_begin(bp r, ofs_u32 no, unsigned links, unsigned flags, ofs_u32 recno)
{
    unsigned cnt = (unsigned)(F->rsize / 512 + 1);
    fmemset(r, 0, (unsigned)F->rsize);
    fmemcpy(r, "FILE", 4);
    wr16(r + 4, 0x30);
    wr16(r + 6, cnt);
    wr16(r + 0x10, seq_of(no));
    wr16(r + 0x12, links);
    P = (0x30 + 2 * cnt + 7) & ~7U;
    wr16(r + 0x14, P);
    wr16(r + 0x16, flags);
    wr32(r + 0x1C, F->rsize);
    wr32(r + 0x2C, recno);
    R = r;
}

static void rec_end(unsigned next)
{
    wr32(R + P, 0xFFFFFFFFUL);
    wr32(R + 0x18, P + 8);
    wr16(R + 0x28, next);
    mst(R, (unsigned)F->rsize);
}

/* a resident attribute with len bytes of value; the value, zeroed */
static bp res(ofs_u32 type, const char *name, unsigned inst, unsigned rflags, unsigned len)
{
    unsigned nl = (unsigned)strlen(name), vo = (0x18 + 2 * nl + 7) & ~7U, l = (vo + len + 7) & ~7U;
    A = R + P;
    wr32(A, type);
    wr32(A + 4, l);
    A[9] = (ofs_u8)nl;
    wr16(A + 10, 0x18);
    wr16(A + 14, inst);
    wr32(A + 0x10, len);
    wr16(A + 0x14, vo);
    A[0x16] = (ofs_u8)rflags;
    utf16(A + 0x18, name);
    P += l;
    return A + vo;
}

/* l more bytes of value for the last attribute (index entries) */
static void grow(unsigned l)
{
    wr32(A + 4, rd32(A + 4) + l);
    wr32(A + 0x10, rd32(A + 0x10) + l);
    P += l;
}

static unsigned sbytes(ofs_s64 v)
{
    unsigned n = 1;
    while (v < -128 || v > 127) { v /= 256; ++n; }
    return n;
}

/* one mapping pair */
static bp pair(bp m, ofs_u32 len, ofs_u32 lcn, ofs_s64 *prev)
{
    bp h = m++;
    unsigned nl = sbytes((ofs_s64)len), nd = 0, i;
    ofs_s64 d = 0;
    for (i = 0; i < nl; ++i) *m++ = (ofs_u8)((ofs_u64)len >> (8 * i));
    if (lcn != SPARSE) {
        d = (ofs_s64)lcn - *prev;
        nd = sbytes(d);
        for (i = 0; i < nd; ++i) *m++ = (ofs_u8)((ofs_u64)d >> (8 * i));
        *prev = lcn;
    }
    *h = (ofs_u8)(nd << 4 | nl);
    return m;
}

/* a non-resident attribute: the runs of file k, or $Bad's runs for
   k == NK */
static void nonres(ofs_u32 type, const char *name, unsigned inst, unsigned k, ofs_u64 size, ofs_u64 init)
{
    unsigned nl = (unsigned)strlen(name), mo = (0x40 + 2 * nl + 7) & ~7U, i, j, l;
    ofs_u64 vcn = 0;
    ofs_s64 prev = 0;
    ofs_u32 c = 0;
    bp m;
    A = R + P;
    m = A + mo;
    if (k < NK)
        for (i = 0; i < nrun[k]; ++i) {
            m = pair(m, runs[k][i].len, runs[k][i].lcn, &prev);
            vcn += runs[k][i].len;
        }
    else {
        for (i = 0; i < nbad && bad[i] < F->clusters; i = j) {
            for (j = i + 1; j < nbad && bad[j] <= bad[j - 1] + 1 && bad[j] < F->clusters; ++j) ;
            if ((unsigned)(m - R) + 2 * 11 + 1 + 8 + 7 > F->rsize) { OVF = 1; break; }
            if (bad[i] > c) m = pair(m, bad[i] - c, SPARSE, &prev);
            m = pair(m, bad[j - 1] - bad[i] + 1, bad[i], &prev);
            c = bad[j - 1] + 1;
        }
        if (c < F->clusters) m = pair(m, F->clusters - c, SPARSE, &prev);
        vcn = F->clusters;
    }
    *m++ = 0;
    l = ((unsigned)(m - A) + 7) & ~7U;
    wr32(A, type);
    wr32(A + 4, l);
    A[8] = 1;
    A[9] = (ofs_u8)nl;
    wr16(A + 10, 0x40);
    wr16(A + 14, inst);
    wr64(A + 0x18, vcn - 1);
    wr16(A + 0x20, mo);
    wr64(A + 0x28, vcn * CB);
    wr64(A + 0x30, size);
    wr64(A + 0x38, init);
    utf16(A + 0x40, name);
    P += l;
}

/* the $FILE_NAME of system file no */
static unsigned fname_len(ofs_u32 no) { return 0x42 + 2 * (unsigned)strlen(sysname[no]); }
static void fname(bp v, ofs_u32 no)
{
    ofs_u64 alloc = 0, size = 0;
    ofs_u32 attrs = 0x06, parent = no > 23 ? 11 : 5;
    unsigned i;
    switch ((unsigned)no) {
    case 0: size = fsize[K_MFT]; alloc = round_cl(size); break;
    case 1: alloc = size = fsize[K_MIRR]; break;
    case 2: alloc = size = fsize[K_LOG]; break;
    case 4: size = ATTRDEF_LEN; alloc = attrdef_res ? size : round_cl(size); break;
    case 6: size = fsize[K_BITMAP]; alloc = round_cl(size); break;
    case 7: size = 8192; alloc = round_cl(size); break;
    case 10: size = UPCASE_LEN; alloc = round_cl(size); break;
    case 5: case 11: attrs = 0x10000006UL; break;
    case 9: attrs = 0x20000006UL; break;
    default: if (no > 23) attrs = 0x20000026UL;
    }
    wr64(v, parent | (ofs_u64)parent << 48);
    for (i = 0; i < 4; ++i) wr64(v + 8 + 8 * i, F->time);
    wr64(v + 0x28, alloc);
    wr64(v + 0x30, size);
    wr32(v + 0x38, attrs);
    v[0x40] = (ofs_u8)strlen(sysname[no]);
    v[0x41] = 3;                        /* Win32 and DOS */
    utf16(v + 0x42, sysname[no]);
}

/* a directory index entry for system file no; its length */
static unsigned ientry(bp e, ofs_u32 no)
{
    unsigned kl = fname_len(no), l = (16 + kl + 7) & ~7U;
    fname(e + 16, no);
    wr32(e, no);
    wr16(e + 6, seq_of(no));
    wr16(e + 8, l);
    wr16(e + 10, kl);
    return l;
}

/* an empty resident index; its value */
static bp iroot(const char *name, unsigned inst, ofs_u32 type, ofs_u32 coll)
{
    bp v = res(0x90, name, inst, 0, 0x30);
    wr32(v, type);
    wr32(v + 4, coll);
    wr32(v + 8, ISIZE);
    v[12] = (ofs_u8)(CB <= ISIZE ? ISIZE / CB : ISIZE / 512);
    wr32(v + 0x10, 0x10);
    wr32(v + 0x14, 0x20);
    wr32(v + 0x18, 0x20);
    wr16(v + 0x28, 0x10);               /* the end entry */
    wr16(v + 0x2C, 2);
    return v;
}

/* room for an entry of l bytes before the end entry of index root v */
static bp ispace(bp v, unsigned l)
{
    bp e = v + 0x10 + (unsigned)rd32(v + 0x14) - 0x10;
    grow(l);
    fmemcpy(e + l, e, 0x10);
    fmemset(e, 0, l);
    wr32(v + 0x14, rd32(v + 0x14) + l);
    wr32(v + 0x18, rd32(v + 0x18) + l);
    return e;
}

/* initialize_quota: the default limits and the Administrators' entry */
static void quota_q(bp v, ofs_u32 owner)
{
    unsigned l = owner == 1 ? 0x48 : 0x58;
    bp e = ispace(v, l), d = e + 0x14;
    wr16(e, 0x14);
    wr16(e + 2, l - 0x18);
    wr16(e + 8, l);
    wr16(e + 10, 4);
    wr32(e + 0x10, owner);
    wr32(d, 2);                         /* version */
    wr32(d + 4, 1);                     /* default limits */
    wr64(d + 0x10, F->time);
    wr64(d + 0x18, ~(ofs_u64)0);        /* threshold */
    wr64(d + 0x20, ~(ofs_u64)0);        /* limit */
    if (owner != 1) sid(d + 0x30, 32, 544);
}

/* initialize_secure: the index entries of the two descriptors in $SDS */
static const ofs_u32 sds_hash[2] = { 0xF80312F0UL, 0x00B32451UL };   /* of ids 0x100, 0x101 */

static void secure_sdh(bp v)
{
    unsigned i, id;
    bp e;
    for (i = 0; i < 2; ++i) {           /* by hash: 0x101 first */
        id = 0x101 - i;
        e = ispace(v, 0x30);
        wr16(e, 0x18); wr16(e + 2, 0x14); wr16(e + 8, 0x30); wr16(e + 10, 8);
        wr32(e + 0x10, sds_hash[id - 0x100]); wr32(e + 0x14, id);
        wr32(e + 0x18, sds_hash[id - 0x100]); wr32(e + 0x1C, id);
        wr32(e + 0x20, (id - 0x100) * 0x80UL); wr32(e + 0x28, 0x7C);
        wr32(e + 0x2C, 0x00490049UL);
    }
}

static void secure_sii(bp v)
{
    unsigned i;
    bp e;
    for (i = 0; i < 2; ++i) {           /* by id */
        e = ispace(v, 0x28);
        wr16(e, 0x14); wr16(e + 2, 0x14); wr16(e + 8, 0x28); wr16(e + 10, 4);
        wr32(e + 0x10, 0x100 + i);
        wr32(e + 0x14, sds_hash[i]); wr32(e + 0x18, 0x100 + i);
        wr32(e + 0x1C, i * 0x80UL); wr32(e + 0x24, 0x7C);
    }
}

/* MFT record no into r */
static void record(bp r, ofs_u32 no)
{
    unsigned flags, n, i, inst;
    ofs_u32 attrs, secid;
    bp v, w;
    if (no >= NSYS) {
        rec_begin(r, no, 0, 0, 0);
        rec_end(0);
        return;
    }
    flags = no < 16 || no > 23 ? 1 : 0;
    if (no == 5 || no == 11) flags |= 2;
    if (no == 9) flags |= 8;
    if (no > 23) flags |= 4 | 8;
    rec_begin(r, no, no < 12 || no > 23 ? 1 : 0, flags, no < 16 || no > 23 ? no : 0);
    /* $STANDARD_INFORMATION */
    attrs = 0x06;
    if (no == 5 || no > 23) attrs |= 0x20;
    if (no == 9 || no > 23) attrs |= 0x20000000UL;
    secid = no == 9 || no == 11 || no > 23 ? 0x101 : no < 11 && (0x547UL >> no & 1) ? 0x100 : 0;
    v = res(0x10, "", 0, 0, secid ? 72 : 48);
    for (i = 0; i < 4; ++i) wr64(v + 8 * i, F->time);
    wr32(v + 0x20, attrs);
    if (secid) wr32(v + 0x34, secid);
    if (no > 11 && no < 24) {
        if (no < 16) {
            sys_sd(res(0x50, "", 2, 0, 0x64), RW_SD, 0);
            res(0x80, "", 1, 0, 0);
            rec_end(3);
        } else rec_end(1);
        return;
    }
    /* $FILE_NAME: its instance as mkntfs numbered it */
    inst = no == 8 || no == 10 ? 3 : no == 0 || no == 1 || no == 2 || no == 4 || no == 6 || no == 7 ? 2 : 1;
    fname(res(0x30, "", inst, 1, fname_len(no)), no);
    switch ((unsigned)no) {
    case 0:
        nonres(0x80, "", 1, K_MFT, fsize[K_MFT], fsize[K_MFT]);
        nonres(0xB0, "", 3, K_MFTBMP, fsize[K_MFTBMP], fsize[K_MFTBMP]);
        rec_end(4);
        break;
    case 1: case 2:
        n = no == 1 ? K_MIRR : K_LOG;
        nonres(0x80, "", 1, n, fsize[n], fsize[n]);
        rec_end(3);
        break;
    case 3:
        sys_sd(res(0x50, "", 2, 0, 0x64), RW_SD, 0);
        v = res(0x60, "", 4, 0, 2 * F->label_len);
        for (i = 0; i < F->label_len; ++i) wr16(v + 2 * i, F->label[i]);
        v = res(0x70, "", 5, 0, 12);
        v[8] = 3;                       /* NTFS 3.1 */
        v[9] = 1;
        res(0x80, "", 3, 0, 0);
        rec_end(6);
        break;
    case 4: case 7:
        sys_sd(res(0x50, "", 3, 0, 0x64), RD_SD, 0);
        n = no == 4 ? K_ATTRDEF : K_BOOT;
        if (no == 4 && attrdef_res) attrdef(res(0x80, "", 1, 0, ATTRDEF_LEN));
        else nonres(0x80, "", 1, n, fsize[n], fsize[n]);
        rec_end(4);
        break;
    case 5:
        nonres(0x50, "", 2, K_ROOTSD, ROOTSD_LEN, ROOTSD_LEN);
        v = iroot("$I30", 3, 0x30, 1);  /* a large index: its one block holds the entries */
        v[0x1C] = 1;
        grow(8);                        /* the end entry points to block 0 */
        wr16(v + 0x28, 0x18);
        wr16(v + 0x2C, 3);
        wr32(v + 0x14, 0x28);
        wr32(v + 0x18, 0x28);
        nonres(0xA0, "$I30", 5, K_INDEX, ISIZE, ISIZE);
        res(0xB0, "$I30", 4, 0, 8)[0] = 1;
        rec_end(6);
        break;
    case 6:
        nonres(0x80, "", 1, K_BITMAP, fsize[K_BITMAP], fsize[K_BITMAP]);
        rec_end(3);
        break;
    case 8:
        res(0x80, "", 2, 0, 0);
        nonres(0x80, "$Bad", 1, NK, (ofs_u64)F->clusters * CB, 0);
        rec_end(4);
        break;
    case 9:
        nonres(0x80, "$SDS", 2, K_SDS, SDS_LEN, SDS_LEN);
        secure_sdh(iroot("$SDH", 3, 0, 0x12));
        secure_sii(iroot("$SII", 4, 0, 0x10));
        rec_end(5);
        break;
    case 10:
        nonres(0x80, "", 1, K_UPCASE, UPCASE_LEN, UPCASE_LEN);
        v = res(0x80, "$Info", 2, 0, 32);
        wr32(v, 32);
        wr64(v + 8, ((ofs_u64)0xDADC7E77UL << 32) | 0x6B1B690CUL);    /* its CRC-64 */
        rec_end(4);
        break;
    case 11:
        v = iroot("$I30", 2, 0x30, 1);
        ientry(ispace(v, (16 + fname_len(25) + 7) & ~7U), 25);
        ientry(ispace(v, (16 + fname_len(24) + 7) & ~7U), 24);
        ientry(ispace(v, (16 + fname_len(26) + 7) & ~7U), 26);
        rec_end(3);
        break;
    case 24:
        v = iroot("$O", 3, 0, 0x11);
        w = ispace(v, 0x28);
        wr16(w, 0x20); wr16(w + 2, 4); wr16(w + 8, 0x28); wr16(w + 10, 0x10);
        sid(w + 0x10, 32, 544);
        wr32(w + 0x20, 0x100);
        wr32(w + 0x24, 32);
        v = iroot("$Q", 2, 0, 0x10);
        quota_q(v, 1);
        quota_q(v, 0x100);
        rec_end(4);
        break;
    default:                            /* $ObjId, $Reparse: empty */
        iroot(no == 25 ? "$O" : "$R", 2, 0, 0x13);
        rec_end(3);
    }
}

/* ---- the other files ---- */

static void index_block(bp b)
{
    static const ofs_u8 order[12] = { 4, 8, 6, 7, 11, 2, 0, 1, 9, 10, 3, 5 };
    unsigned cnt = ISIZE / 512 + 1, eo = (0x10 + 2 * cnt + 7) & ~7U, p = 0x18 + eo, i;
    fmemcpy(b, "INDX", 4);
    wr16(b + 4, 0x28);
    wr16(b + 6, cnt);
    for (i = 0; i < 12; ++i) p += ientry(b + p, order[i]);
    wr16(b + p + 8, 0x10);
    wr16(b + p + 12, 2);
    p += 0x10;
    wr32(b + 0x18, eo);
    wr32(b + 0x1C, p - 0x18);
    wr32(b + 0x20, ISIZE - 0x18);
    mst(b, ISIZE);
}

static void boot_sector(bp b)
{
    /* BIOS entry prints a non-system-disk message and invokes INT 18h */
    static const ofs_u8 code[] = {
        0xFA,0x31,0xC0,0x8E,0xD8,0xFB,0xBE,0x6D,0x7C,
        0xAC,0x08,0xC0,0x74,0x06,0xB4,0x0E,0xCD,0x10,0xEB,0xF5,
        0xCD,0x18,0xEB,0xFE,0x90
    };
    unsigned i;
    b[0] = 0xEB; b[1] = 0x52; b[2] = 0x90;
    fmemcpy(b + 3, "NTFS    ", 8);
    wr16(b + 11, BPS);
    b[13] = (ofs_u8)(1U << F->cshift);
    b[0x15] = 0xF8;
    wr16(b + 0x18, F->spt);
    wr16(b + 0x1A, F->heads);
    wr32(b + 0x1C, (ofs_u64)F->hidden >> 31 >> 1 ? 0xFFFFFFFFUL : (ofs_u32)F->hidden);
    b[0x24] = 0x80;
    b[0x26] = 0x80;
    wr64(b + 0x28, (ofs_u64)F->sectors - 1);
    wr64(b + 0x30, F->mft_lcn);
    wr64(b + 0x38, F->mirr_lcn);
    if (F->rsize >= CB) b[0x40] = (ofs_u8)(F->rsize / CB);
    else {
        for (i = 0; (1UL << i) < F->rsize; ++i) ;
        b[0x40] = (ofs_u8)(256 - i);
    }
    b[0x44] = (ofs_u8)(ISIZE >= CB ? ISIZE / CB : 256 - 12);
    wr64(b + 0x48, F->serial);
    fmemcpy(b + 0x54, code, sizeof(code));
    fmemcpy(b + 0x6D, "Non-system disk\r\n", 18);
    b[510] = 0x55;
    b[511] = 0xAA;
}

/* bits from..to-1 of a bitmap of which b holds n bytes from bit base on */
static void bits(bp b, ofs_u64 base, unsigned n, ofs_u64 from, ofs_u64 to)
{
    ofs_u64 hi = base + (ofs_u64)n * 8, c;
    if (from < base) from = base;
    if (to > hi) to = hi;
    for (c = from; c < to; ++c) b[(unsigned)((c - base) >> 3)] |= (ofs_u8)(1 << (unsigned)((c - base) & 7));
}

static void bitmap(bp b, ofs_u32 off, unsigned n)
{
    ofs_u64 base = (ofs_u64)off * 8;
    unsigned k, i;
    if (off >= fsize[K_BITMAP]) return;
    if (fsize[K_BITMAP] - off < n) n = (unsigned)(fsize[K_BITMAP] - off);
    for (k = 0; k < NK; ++k)
        for (i = 0; i < nrun[k]; ++i) bits(b, base, n, runs[k][i].lcn, (ofs_u64)runs[k][i].lcn + runs[k][i].len);
    for (i = bad_from(base >> 31 >> 1 ? 0xFFFFFFFFUL : (ofs_u32)base); i < nbad && bad[i] < base + (ofs_u64)n * 8; ++i)
        bits(b, base, n, bad[i], (ofs_u64)bad[i] + 1);
    bits(b, base, n, F->clusters, (ofs_u64)fsize[K_BITMAP] * 8);
}

/* n bytes of file k from byte off on */
static void fill(unsigned k, ofs_u32 off, bp b, unsigned n)
{
    unsigned o;
    fmemset(b, 0, n);
    switch (k) {
    case K_MFT: case K_MIRR:
        for (o = 0; o < n; o += (unsigned)F->rsize)
            if ((off + o) / F->rsize < F->mft_recs) record(b + o, (off + o) / F->rsize);
        break;
    case K_MFTBMP:
        if (!off) { b[0] = b[1] = 0xFF; b[3] = 0x07; }    /* 0 to 15, 24 to 26 */
        break;
    case K_LOG: fmemset(b, 0xFF, n); break;
    case K_BOOT: if (!off) boot_sector(b); break;
    case K_ROOTSD: if (!off) root_sd(b); break;
    case K_INDEX: if (!off) index_block(b); break;
    case K_ATTRDEF: if (!off) attrdef(b); break;
    case K_BITMAP: bitmap(b, off, n); break;
    case K_SDS:
        if (!off) sds(b);
        if (0x40000UL >= off && 0x40000UL - off < n) sds(b + (unsigned)(0x40000UL - off));
        break;
    case K_UPCASE:
        if (off < UPCASE_LEN) upcase(b, off / 2, (UPCASE_LEN - off < n ? UPCASE_LEN - off : n) / 2);
        break;
    }
}

static int write_file(unsigned k, ofs_ntfmt_write_fn wr, void *dev, bp buf, unsigned chunk)
{
    ofs_u32 total = clusters_of(k) * CB, off, s, cnt, rs0, rl, in, c;
    unsigned n, i, sh = sshift_of(F);
    bp b;
    for (off = 0; off < total; off += n) {
        n = total - off < chunk ? (unsigned)(total - off) : chunk;
        fill(k, off, buf, n);
        s = off >> sh;
        cnt = n >> sh;
        rs0 = 0;
        b = buf;
        for (i = 0; cnt && i < nrun[k]; ++i) {
            rl = runs[k][i].len << F->cshift;
            if (s < rs0 + rl) {
                in = s - rs0;
                c = rl - in < cnt ? rl - in : cnt;
                if (wr(dev, ((ofs_lba)runs[k][i].lcn << F->cshift) + in, (unsigned)c, b)) return -1;
                b += (unsigned)c << sh;
                s += c;
                cnt -= c;
            }
            rs0 += rl;
        }
    }
    return 0;
}

int ofs_ntfmt_write(struct ofs_ntfmt *f, ofs_ntfmt_write_fn wr, void *dev,
                    const ofs_u32 *badlist, unsigned badcount, ofs_u8 OFS_FAR *buf, unsigned nbuf)
{
    static const ofs_u8 order[] = { K_MFT, K_MIRR, K_MFTBMP, K_BITMAP, K_ROOTSD, K_INDEX,
                                    K_ATTRDEF, K_SDS, K_UPCASE, K_LOG };
    ofs_u32 have;
    unsigned k, i, chunk;
    F = f; bad = badlist; nbad = badcount; OVF = 0;
    BPS = 1U << sshift_of(f);
    CB = (ofs_u32)BPS << f->cshift;
    have = (ofs_u32)nbuf * BPS;
    if (have < 8192) return -3;
    for (chunk = 8192; (ofs_u32)chunk * 2 <= have && chunk < MAXCHUNK; chunk *= 2) ;
    memset(nrun, 0, sizeof nrun);
    fsize[K_BOOT] = 8192;
    fsize[K_MFTBMP] = ((f->mft_recs + 7) / 8 + 7) & ~7UL;
    fsize[K_MFT] = f->mft_recs * f->rsize;
    fsize[K_MIRR] = f->mirr_len * CB;
    fsize[K_LOG] = f->log_len * CB;
    fsize[K_ROOTSD] = ROOTSD_LEN;
    fsize[K_INDEX] = ISIZE;
    fsize[K_ATTRDEF] = ATTRDEF_LEN;
    fsize[K_BITMAP] = f->bitmap_len;
    fsize[K_SDS] = SDS_LEN;
    fsize[K_UPCASE] = UPCASE_LEN;
    add_run(K_BOOT, 0, f->boot_len);
    add_run(K_MFTBMP, f->mftbmp_lcn, 1);
    add_run(K_MFT, f->mft_lcn, f->mft_len);
    add_run(K_MIRR, f->mirr_lcn, f->mirr_len);
    add_run(K_LOG, f->log_lcn, f->log_len);
    for (k = 0; k < K_ROOTSD; ++k) {    /* the fixed files cannot move */
        i = bad_from(runs[k][0].lcn);
        if (i < nbad && bad[i] - runs[k][0].lcn < runs[k][0].len) return -2;
    }
    /* mkntfs' add_attr_data: resident when it fits the record with 512
       bytes to spare (after $STANDARD_INFORMATION, 72 bytes) */
    i = (0x30 + 2 * (unsigned)(f->rsize / 512 + 1) + 7) & ~7U;
    attrdef_res = i + 0x18 + 48 + 8 + 24 + ATTRDEF_LEN <= f->rsize - 512;
    zone = f->zone_end;
    for (k = K_ROOTSD; k < NK; ++k)
        if ((k != K_ATTRDEF || !attrdef_res) && scatter(k)) return -2;
    record(buf, 8);                     /* does $Bad fit? */
    if (OVF) return -2;
    /* no old file system while this one is incomplete */
    fmemset(buf, 0, BPS);
    if (wr(dev, 0, 1, buf)) return -1;
    for (i = 0; i < sizeof order; ++i)
        if (write_file(order[i], wr, dev, buf, chunk)) return -1;
    fmemset(buf, 0, BPS);
    boot_sector(buf);
    if (wr(dev, f->sectors - 1, 1, buf)) return -1;
    return write_file(K_BOOT, wr, dev, buf, chunk);
}
