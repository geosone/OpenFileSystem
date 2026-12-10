/* SPDX-License-Identifier: GPL-2.0-or-later */
/* NTFS volume check (see ofs/ntfs_check.h), the structures after
   ntfs-3g's layout.h.  The volume is read here, not through ntfs.c, so a
   damage is reported where the reader would trust it.  Memory stays
   bounded: the clusters in a window of the caller (passes), a directory's
   index walked with one block buffer (a block read again when the walk
   comes back up to it), a file's names looked up in its directory's
   B-tree instead of tables of all names.  Errors about the structure come
   in the first pass, the clusters of the window in each. */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "ofs/ntfs_check.h"

#define MAXS     OFS_NTFSCHK_MAXSECT
#define MAXREC   OFS_NTFS_MAXREC
#ifdef OFS_NTFSCHK_DOS_LIMITS
#define MAXRUNS  48             /* runs kept of an attribute that is read */
#define DEF_MFTRUNS 256
#define SEENMAX  16384UL        /* index blocks of a directory kept track of */
#define DBMMAX   2048           /* bytes of an index $BITMAP read */
#else
#define MAXRUNS  128
#define DEF_MFTRUNS 2048
#define SEENMAX  65536UL
#define DBMMAX   8192
#endif
#ifndef OFS_NTFSCHK_MFTRUNS
#define OFS_NTFSCHK_MFTRUNS DEF_MFTRUNS   /* ... of $MFT */
#endif
#define MAXDEPTH 16             /* index levels followed */
#define MAXSHOWN 200            /* messages shown; the rest only counted */
#define MAXRANGE 10             /* cluster ranges listed of each kind */
#define NONE     0xFFFFFFFFUL
#define NOBUF    ((ofs_lba)-1)
#define T_LIST   0x20UL
#define T_FNAME  0x30UL
#define T_VOLINF 0x70UL
#define T_DATA   0x80UL
#define T_IROOT  0x90UL
#define T_IALLOC 0xA0UL
#define T_BITMAP 0xB0UL

struct run { ofs_u32 vcn, len, lcn; };       /* lcn NONE: sparse */
struct bcache { ofs_u32 blk; ofs_u8 b[512]; };  /* a block of a bitmap or $UpCase */
struct runs { unsigned n, cap; struct run *r; };
/* an attribute gathered over its extents (collect) */
struct attr {
    int found, resident, over;
    ofs_u64 alloc, size, init;
    ofs_u32 vlen;                /* resident: the value's length */
    struct runs *rs;             /* non-resident: its runs */
    ofs_u8 *val;                 /* resident: the value, up to vmax bytes */
    ofs_u32 vmax;
};
/* a runlist walked run by run */
struct rit { const ofs_u8 *p, *end; ofs_u32 vcn; ofs_s64 lcn; unsigned out; };

static struct ofs_ntfschk *C;
static unsigned dshift, cshift;              /* device sector, blocks per cluster: shifts */
static ofs_u32 cb, rs, isize, nclu, nrec, mft_lcn, mirr_lcn;
static ofs_u64 totsec;
static struct { ofs_lba lba; ofs_u8 b[MAXS]; } dsec;
static ofs_u8 boot[MAXS], bak[MAXS];
static ofs_u8 rec[MAXREC], rec2[MAXREC], rec3[MAXREC], idx[MAXREC], rootv[MAXREC];
static ofs_u8 alist[MAXREC];
static ofs_u32 alen;
static ofs_u8 mbmv[MAXREC];                  /* $MFT's $BITMAP when resident */
static ofs_u32 mbm_len;
static int mbm_res, mbm_ok, bm_ok, up_ok;
static ofs_u64 bm_size, mbm_size, ia_size;
static struct run mftra[OFS_NTFSCHK_MFTRUNS], bmra[MAXRUNS], mbmra[MAXRUNS], upra[MAXRUNS], iara[MAXRUNS],
                  dbmra[MAXRUNS], tmpra[MAXRUNS];
static struct runs mftr = { 0, OFS_NTFSCHK_MFTRUNS, mftra }, bmr = { 0, MAXRUNS, bmra },
                   mbmr = { 0, MAXRUNS, mbmra }, upr = { 0, MAXRUNS, upra }, iar = { 0, MAXRUNS, iara },
                   dbmr = { 0, MAXRUNS, dbmra }, tmpr = { 0, MAXRUNS, tmpra };
static struct bcache upc[2], bmc, mbc;
static unsigned up_next;
static ofs_u32 root_dir, idx_dir, idx_k, root_len;
static ofs_u8 seen[SEENMAX / 8];
static ofs_u8 dbm[DBMMAX];
static ofs_u32 dbm_len;
static ofs_u8 last[2 * 255];
static unsigned last_len;
static int have_last;
static ofs_u32 lo, hi;                       /* the window: clusters lo .. hi-1 */
static int first;                            /* the first pass */
static unsigned shown, ncross, nranges[2];
static ofs_u32 range_start[2], range_len[2];
static char text[900], nm1[260], nm2[260];
/* repairing */
static ofs_u8 wrec[MAXREC], wbuf[MAXREC], ent[16 + 0x42 + 2 * 255 + 8];
static int wr, log_done, damaged;            /* damaged: a record not read: lost clusters stay */
static unsigned mirr_n;
static struct run logra[MAXRUNS], mirra[1];
static struct runs logr = { 0, MAXRUNS, logra }, mirrr = { 0, 1, mirra };
static ofs_u32 ins_k, ins_off;               /* where lookup would put the name */
static ofs_u8 vinf[16];
static ofs_u32 vinf_len;

static ofs_u16 rd16(const ofs_u8 *p) { return (ofs_u16)(p[0] | (unsigned)p[1] << 8); }
static ofs_u32 rd32(const ofs_u8 *p) { return rd16(p) | (ofs_u32)rd16(p + 2) << 16; }
static ofs_u64 rd64(const ofs_u8 *p) { return rd32(p) | (ofs_u64)rd32(p + 4) << 32; }
static void wr16(ofs_u8 *p, ofs_u16 x) { p[0] = (ofs_u8)x; p[1] = (ofs_u8)(x >> 8); }
static void wr32(ofs_u8 *p, ofs_u32 x) { wr16(p, (ofs_u16)x); wr16(p + 2, (ofs_u16)(x >> 16)); }
static void wr64(ofs_u8 *p, ofs_u64 x) { wr32(p, (ofs_u32)x); wr32(p + 4, (ofs_u32)(x >> 32)); }

static void report(int level, const char *fmt, ...)
{
    va_list a;
    if (level == OFS_NTFSCHK_ERROR) ++C->errors;
    if (level == OFS_NTFSCHK_WARN) ++C->warnings;
    if (level == OFS_NTFSCHK_FIXED) ++C->fixed;
    if (level != OFS_NTFSCHK_INFO && ++shown > MAXSHOWN) {
        if (shown == MAXSHOWN + 1) C->msg(C->ctx, OFS_NTFSCHK_INFO, "(further messages only counted)");
        return;
    }
    va_start(a, fmt);
    vsprintf(text, fmt, a);
    va_end(a);
    C->msg(C->ctx, level, text);
}

/* a UTF-16 name (n characters at p) for a message */
static const char *name_of(const ofs_u8 *p, unsigned n, char *out)
{
    unsigned i, j, k;
    ofs_u16 c;
    for (i = j = 0; i < n && j < 255; ++i) {
        c = rd16(p + 2 * i);
        if (c >= 0x20 && c < 0x80) { out[j++] = (char)c; continue; }
        out[j] = '?';
        if (C->cp && c >= 0x80)
            for (k = 0; k < 128; ++k) if (C->cp->uni[k] == c) { out[j] = (char)(0x80 + k); break; }
        ++j;
    }
    out[j] = 0;
    return out;
}

/* ---- reading ---- */

/* block lba (512 bytes) of the volume into b */
static int blk(ofs_lba lba, ofs_u8 *b)
{
    unsigned sh = dshift - 9;
    ofs_lba dev = lba >> sh;
    if (dsec.lba != dev) {
        dsec.lba = NOBUF;
        if (C->read(C->dev, C->start + dev, dsec.b)) return -1;
        dsec.lba = dev;
    }
    memcpy(b, dsec.b + ((unsigned)(lba & ((1u << sh) - 1)) << 9), 512);
    return 0;
}

/* block b of the data whose runs are r: *lba (NOBUF: sparse); -1 when no run has it */
static int run_blk(const struct runs *r, ofs_u32 b, ofs_lba *lba)
{
    ofs_u32 vcn = b >> cshift;
    unsigned i;
    for (i = 0; i < r->n; ++i)
        if (vcn >= r->r[i].vcn && vcn - r->r[i].vcn < r->r[i].len) {
            if (r->r[i].lcn == NONE) *lba = NOBUF;
            else *lba = ((ofs_lba)(r->r[i].lcn + (vcn - r->r[i].vcn)) << cshift) +
                        (b & ((1UL << cshift) - 1));
            return 0;
        }
    return -1;
}

/* n blocks of the data of r from block b0: 0, -1 outside its runs, -2 read error */
static int data_read(const struct runs *r, ofs_u32 b0, unsigned n, ofs_u8 *b)
{
    unsigned i;
    ofs_lba lba;
    for (i = 0; i < n; ++i, b += 512) {
        if (run_blk(r, b0 + i, &lba)) return -1;
        if (lba == NOBUF) memset(b, 0, 512);
        else if (blk(lba, b)) return -2;
    }
    return 0;
}

static unsigned attr_at(const ofs_u8 *b, ofs_u32 at, int *bad);
static int name_is(const ofs_u8 *a, int i30);
static int rec_load(ofs_u32 no, ofs_u8 *b);
#define FIRST_ATTR(b, bad) attr_at(b, rd16((b) + 0x14), bad)
#define NEXT_ATTR(b, at, bad) attr_at(b, (at) + rd32((b) + (at) + 4), bad)

/* ---- writing ---- */

/* repairs of the structure: with a write function, in the first pass */
static int fixing(void) { return first && wr; }

static int blk_raw_put(ofs_lba lba, const ofs_u8 *b)
{
    unsigned sh = dshift - 9;
    ofs_lba dev = lba >> sh;
    if (dsec.lba != dev) {
        dsec.lba = NOBUF;
        if (C->read(C->dev, C->start + dev, dsec.b)) return -1;
        dsec.lba = dev;
    }
    memcpy(dsec.b + ((unsigned)(lba & ((1u << sh) - 1)) << 9), b, 512);
    if (C->write(C->dev, C->start + dev, dsec.b)) { dsec.lba = NOBUF; return -1; }
    return 0;
}

/* $LogFile emptied (all 0xFF, as mkntfs and ntfs-3g leave it): what it
   holds would be played again over the repairs by Windows */
static int log_reset(void)
{
    static ofs_u8 fill[512];
    unsigned i;
    ofs_u32 b;
    ofs_lba lba;
    memset(fill, 0xFF, sizeof(fill));
    for (i = 0; i < logr.n; ++i)
        for (b = 0; b < logr.r[i].len << cshift; ++b) {
            if (logr.r[i].lcn == NONE) break;
            lba = ((ofs_lba)logr.r[i].lcn << cshift) + b;
            if (blk_raw_put(lba, fill)) return -1;
        }
    return 0;
}

/* block lba (512 bytes) of the volume from b ($LogFile emptied first) */
static int blk_put(ofs_lba lba, const ofs_u8 *b)
{
    if (!log_done) {
        log_done = 1;
        if (log_reset()) return -1;
    }
    return blk_raw_put(lba, b);
}

/* n blocks of the data of r from block b0 (not into a hole) */
static int data_put(const struct runs *r, ofs_u32 b0, unsigned n, const ofs_u8 *b)
{
    unsigned i;
    ofs_lba lba;
    for (i = 0; i < n; ++i, b += 512)
        if (run_blk(r, b0 + i, &lba) || lba == NOBUF || blk_put(lba, b)) return -1;
    return 0;
}

/* a record or index block of size bytes (fixed up in b) sealed with the
   next update sequence number into wbuf */
static int seal(ofs_u8 *b, unsigned size)
{
    unsigned ofs = rd16(b + 4), cnt = rd16(b + 6), i;
    ofs_u16 usn = (ofs_u16)(rd16(b + ofs) + 1);
    if (cnt != size / 512 + 1 || ofs + 2 * cnt > 512) return -1;
    if (!usn || usn == 0xFFFF) usn = 1;
    wr16(b + ofs, usn);
    memcpy(wbuf, b, size);
    for (i = 1; i < cnt; ++i) {
        wbuf[ofs + 2 * i] = b[i * 512 - 2];
        wbuf[ofs + 2 * i + 1] = b[i * 512 - 1];
        wr16(wbuf + i * 512 - 2, usn);
    }
    return 0;
}

/* record no from b (fixed up; stays so), and its copy in $MFTMirr */
static int rec_write(ofs_u32 no, ofs_u8 *b)
{
    unsigned n = (unsigned)(rs / 512);
    ofs_u32 b0 = (ofs_u32)((ofs_u64)no * rs >> 9);
    if (seal(b, (unsigned)rs) || data_put(&mftr, b0, n, wbuf)) return -1;
    return no < mirr_n ? data_put(&mirrr, b0, n, wbuf) : 0;
}

/* the bits from .. from+len-1 of a bitmap (runs r, size bytes) on or off */
static int bits_put(const struct runs *r, ofs_u64 size, ofs_u32 from, ofs_u32 len, int on, struct bcache *c)
{
    ofs_u32 no, b;
    for (no = from; no - from < len; ) {
        b = no >> 12;
        if ((ofs_u64)(no >> 3) >= size) return -1;
        if (c->blk != b) {
            c->blk = NONE;
            if (data_read(r, b, 1, c->b)) return -1;
            c->blk = b;
        }
        for (; no - from < len && no >> 12 == b; ++no)
            if (on) c->b[(no >> 3) & 511] |= (ofs_u8)(1 << (no & 7));
            else c->b[(no >> 3) & 511] &= (ofs_u8)~(1 << (no & 7));
        if (data_put(r, b, 1, c->b)) { c->blk = NONE; return -1; }
    }
    return 0;
}

/* a resident attribute's value (type, $I30 or no name) of record no
   overwritten with len bytes of the same length */
static int res_store(ofs_u32 no, ofs_u32 type, int i30, const ofs_u8 *val, ofs_u32 len)
{
    unsigned at;
    int bad;
    ofs_u8 *a;
    if (rec_load(no, wrec)) return -1;
    for (at = FIRST_ATTR(wrec, &bad); at; at = NEXT_ATTR(wrec, at, &bad)) {
        a = wrec + at;
        if (rd32(a) == type && !a[8] && name_is(a, i30) && rd32(a + 0x10) == len) {
            memcpy(a + rd16(a + 0x14), val, len);
            return rec_write(no, wrec);
        }
    }
    return -1;
}

/* the update sequence fixups of a record or index block */
static int fixup(ofs_u8 *b, unsigned size)
{
    unsigned ofs = rd16(b + 4), cnt = rd16(b + 6), i;
    if (cnt < 2 || cnt - 1 != size / 512 || ofs + 2 * cnt > 512) return -1;
    for (i = 1; i < cnt; ++i) {
        if (rd16(b + i * 512 - 2) != rd16(b + ofs)) return -1;
        b[i * 512 - 2] = b[ofs + 2 * i];
        b[i * 512 - 1] = b[ofs + 2 * i + 1];
    }
    return 0;
}

/* MFT record no as it is on the disk: 0, -1 not in $MFT's runs, -2 read error */
static int rec_raw(ofs_u32 no, ofs_u8 *b)
{
    return data_read(&mftr, (ofs_u32)((ofs_u64)no * rs >> 9), (unsigned)(rs / 512), b);
}

/* record no, fixed up: 0; 1 no record in use; -1 damaged or unreadable */
static int rec_load(ofs_u32 no, ofs_u8 *b)
{
    if (no >= nrec || rec_raw(no, b)) return -1;
    if (memcmp(b, "FILE", 4) || !(rd16(b + 0x16) & 1)) return 1;
    return fixup(b, (unsigned)rs) ? -1 : 0;
}

/* the attribute at offset at of record b (checked against the record), 0
   at the end; *bad when it is damaged */
static unsigned attr_at(const ofs_u8 *b, ofs_u32 at, int *bad)
{
    ofs_u32 used = rd32(b + 0x18), len;
    const ofs_u8 *a = b + at;
    *bad = 0;
    if (used > rs) used = rs;
    if (at + 4 > used) { *bad = 1; return 0; }
    if (rd32(a) == 0xFFFFFFFFUL) return 0;
    if (at + 0x18 > used) { *bad = 1; return 0; }
    len = rd32(a + 4);
    if (len < 0x18 || len > used - at || (len & 7)) { *bad = 1; return 0; }
    if (a[8] ? len < 0x40 || rd16(a + 0x20) > len
             : rd16(a + 0x14) > len || rd32(a + 0x10) > len - rd16(a + 0x14)) { *bad = 1; return 0; }
    if (a[9] && rd16(a + 0x0A) + 2UL * a[9] > len) { *bad = 1; return 0; }
    return (unsigned)at;
}
static int is_i30(const ofs_u8 *nm, unsigned n)
{
    return n == 4 && !memcmp(nm, "$\0I\0" "3\0" "0\0", 8);
}
/* attribute a's name is the one wanted: $I30 (i30) or none */
static int name_is(const ofs_u8 *a, int i30)
{
    return i30 ? is_i30(a + rd16(a + 0x0A), a[9]) : !a[9];
}

static void rit_start(struct rit *it, const ofs_u8 *a)
{
    it->p = a + rd16(a + 0x20);
    it->end = a + rd32(a + 4);
    it->vcn = (ofs_u32)rd64(a + 0x10);
    it->lcn = 0;
    it->out = 0;
}

/* the next run: 1 (a run outside the volume counted in out and given as
   sparse), 0 at the end, -1 a damaged runlist */
static int rit_next(struct rit *it, struct run *r)
{
    unsigned ln, on, i;
    ofs_u64 len = 0, d = 0;
    if (it->p >= it->end || !*it->p) return 0;
    ln = *it->p & 15;
    on = *it->p >> 4;
    if (!ln || ln > 8 || on > 8 || it->p + 1 + ln + on > it->end) return -1;
    ++it->p;
    for (i = 0; i < ln; ++i) len |= (ofs_u64)it->p[i] << (8 * i);
    it->p += ln;
    if (on) {
        for (i = 0; i < on; ++i) d |= (ofs_u64)it->p[i] << (8 * i);
        if (on < 8 && (it->p[on - 1] & 0x80)) d |= ~(ofs_u64)0 << (8 * on);
        it->p += on;
        it->lcn += (ofs_s64)d;
    }
    if (!len || len > 0xFFFFFFFFUL || it->vcn + len > 0xFFFFFFFFUL) return -1;
    r->vcn = it->vcn;
    r->len = (ofs_u32)len;
    r->lcn = NONE;
    if (on) {
        if (it->lcn < 0 || (ofs_u64)it->lcn + len > nclu) ++it->out;
        else r->lcn = (ofs_u32)it->lcn;
    }
    it->vcn += (ofs_u32)len;
    return 1;
}

/* the attribute a into o (a further extent appends its runs) */
static void add_attr(struct attr *o, const ofs_u8 *a)
{
    struct rit it;
    struct run r;
    o->found = 1;
    if (!a[8]) {
        o->resident = 1;
        o->vlen = rd32(a + 0x10);
        o->size = o->vlen;
        if (o->val) memcpy(o->val, a + rd16(a + 0x14), o->vlen < o->vmax ? o->vlen : o->vmax);
        return;
    }
    if (!rd64(a + 0x10)) {
        o->alloc = rd64(a + 0x28);
        o->size = rd64(a + 0x30);
        o->init = rd64(a + 0x38);
    }
    if (!o->rs) return;
    rit_start(&it, a);
    while (rit_next(&it, &r) > 0) {
        if (o->rs->n == o->rs->cap) { o->over = 1; return; }
        o->rs->r[o->rs->n++] = r;
    }
}

/* the value of the attribute list at a (of record b) into alist: 0, -1 unreadable */
static int read_list(const ofs_u8 *a)
{
    struct attr o;
    if (!a[8]) {
        alen = rd32(a + 0x10);
        if (alen > sizeof(alist)) return -1;
        memcpy(alist, a + rd16(a + 0x14), alen);
        return 0;
    }
    memset(&o, 0, sizeof(o));
    tmpr.n = 0;
    o.rs = &tmpr;
    add_attr(&o, a);
    if (o.over || o.size > sizeof(alist)) return -1;
    alen = (ofs_u32)o.size;
    return data_read(&tmpr, 0, (unsigned)((alen + 511) / 512), alist) ? -1 : 0;
}

/* the list attribute of record b, or 0 */
static const ofs_u8 *list_of(const ofs_u8 *b)
{
    int bad;
    unsigned at;
    for (at = FIRST_ATTR(b, &bad); at; at = NEXT_ATTR(b, at, &bad))
        if (rd32(b + at) == T_LIST) return b + at;
    return 0;
}

/* the attribute (type, $I30 or no name) of record no over all its extents:
   0 found, 1 none, -1 the record unreadable.  Uses rec3 and alist. */
static int collect(ofs_u32 no, ofs_u32 type, int i30, struct attr *o)
{
    const ofs_u8 *l, *e, *a;
    unsigned at, p;
    int bad;
    o->found = o->resident = o->over = 0;
    o->alloc = o->size = o->init = 0;
    o->vlen = 0;
    if (o->rs) o->rs->n = 0;
    if (rec_load(no, rec3)) return -1;
    if ((l = list_of(rec3)) != 0) {
        if (read_list(l)) return -1;
        for (p = 0; p + 0x1A <= alen; p += rd16(e + 4)) {
            e = alist + p;
            if (rd16(e + 4) < 0x1A || p + rd16(e + 4) > alen) break;
            if (rd32(e) != type || (i30 ? !is_i30(e + e[7], e[6]) : e[6] != 0)) continue;
            if (rec_load((ofs_u32)rd64(e + 0x10), rec3)) continue;
            for (at = FIRST_ATTR(rec3, &bad); at; at = NEXT_ATTR(rec3, at, &bad)) {
                a = rec3 + at;
                if (rd32(a) == type && name_is(a, i30) && (!a[8] || rd64(a + 0x10) == rd64(e + 8))) {
                    add_attr(o, a);
                    break;
                }
            }
        }
    } else {
        for (at = FIRST_ATTR(rec3, &bad); at; at = NEXT_ATTR(rec3, at, &bad))
            if (rd32(rec3 + at) == type && name_is(rec3 + at, i30)) { add_attr(o, rec3 + at); break; }
    }
    return o->found ? 0 : 1;
}

/* ---- bitmaps, $UpCase ---- */

static int bit_of(const struct runs *r, ofs_u64 size, ofs_u32 no, struct bcache *c)
{
    ofs_u32 b = no >> 12;
    if ((ofs_u64)(no >> 3) >= size) return 0;
    if (c->blk != b) {
        c->blk = NONE;
        if (data_read(r, b, 1, c->b)) return 0;
        c->blk = b;
    }
    return c->b[(no >> 3) & 511] >> (no & 7) & 1;
}

/* the cluster's bit in $Bitmap */
static int bm_bit(ofs_u32 c) { return bm_ok && bit_of(&bmr, bm_size, c, &bmc); }

/* the record's bit in $MFT's $BITMAP */
static int mbm_bit(ofs_u32 no)
{
    if (!mbm_ok) return 1;
    if (mbm_res) return no >> 3 < mbm_len && mbmv[no >> 3] >> (no & 7) & 1;
    return bit_of(&mbmr, mbm_size, no, &mbc);
}

/* the upper case of c by the volume's $UpCase */
static ofs_u16 up(ofs_u16 c)
{
    ofs_u32 b = c >> 8;
    unsigned i;
    if (!up_ok) return ofs_unicode_upper(c);
    for (i = 0; i < 2; ++i) if (upc[i].blk == b) return rd16(upc[i].b + 2 * (c & 255));
    i = up_next;
    up_next ^= 1;
    upc[i].blk = NONE;
    if (data_read(&upr, b, 1, upc[i].b)) return c;
    upc[i].blk = b;
    return rd16(upc[i].b + 2 * (c & 255));
}

/* NTFS's file name collation: by $UpCase, the shorter first, then exactly */
static int name_cmp(const ofs_u8 *a, unsigned an, const ofs_u8 *b, unsigned bn)
{
    unsigned i, n = an < bn ? an : bn;
    ofs_u16 x, y;
    for (i = 0; i < n; ++i) {
        x = up(rd16(a + 2 * i));
        y = up(rd16(b + 2 * i));
        if (x != y) return x < y ? -1 : 1;
    }
    if (an != bn) return an < bn ? -1 : 1;
    for (i = 0; i < n; ++i) {
        x = rd16(a + 2 * i);
        y = rd16(b + 2 * i);
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}

/* ---- directories ---- */

/* the index of directory d: its root value in rootv, the runs of its
   index allocation in iar.  0; 1 not a directory; -1 unreadable */
static int load_dir(ofs_u32 d)
{
    struct attr o;
    int r;
    if (root_dir == d) return 0;
    root_dir = idx_dir = NONE;
    memset(&o, 0, sizeof(o));
    o.val = rootv;
    o.vmax = sizeof(rootv);
    if ((r = collect(d, T_IROOT, 1, &o)) != 0) return r;
    if (!o.resident || o.vlen < 0x20 || o.vlen > sizeof(rootv)) return -1;
    root_len = o.vlen;
    memset(&o, 0, sizeof(o));
    o.rs = &iar;
    ia_size = 0;
    if (collect(d, T_IALLOC, 1, &o) == 0 && !o.resident && !o.over) ia_size = o.size;
    root_dir = d;
    return 0;
}

/* index block k of the directory load_dir has into idx: 0; -1 past the
   allocation, -2 unreadable, -3 not INDX, -4 its update sequence damaged */
static int load_block(ofs_u32 d, ofs_u32 k)
{
    int r;
    if (idx_dir == d && idx_k == k) return 0;
    idx_dir = NONE;
    if ((ofs_u64)(k + 1) * isize > ia_size) return -1;
    if ((r = data_read(&iar, (ofs_u32)((ofs_u64)k * isize >> 9), (unsigned)(isize / 512), idx)) != 0) return -2;
    if (memcmp(idx, "INDX", 4)) return -3;
    if (fixup(idx, (unsigned)isize)) return -4;
    idx_dir = d;
    idx_k = k;
    return 0;
}

/* the index block a child VCN names */
static ofs_u32 block_of(ofs_u64 vcn)
{
    unsigned vbits = cb <= isize ? cshift + 9 : 9;
    return (ofs_u32)((vcn << vbits) / isize);
}

/* the node header h (of size bytes) is sane */
static int node_ok(const ofs_u8 *h, ofs_u32 size)
{
    ofs_u32 f = rd32(h), u = rd32(h + 4);
    return f >= 16 && f < u && u <= size;
}

/* the name (n characters at nm, name space ns) in directory d's index:
   0 found (*ref the record it names), 1 not there, 2 d is no directory,
   -1 its index damaged (the directory's walk reports it) */
static int lookup(ofs_u32 d, const ofs_u8 *nm, unsigned n, unsigned ns, ofs_u64 *ref)
{
    const ofs_u8 *h, *p, *k;
    ofs_u32 size = 0, ef, elen;
    unsigned depth;
    ofs_u32 cur = NONE;
    int r = load_dir(d);
    if (r) return r > 0 ? 2 : -1;
    h = rootv + 16;
    size = root_len - 16;
    for (depth = 0; depth <= MAXDEPTH; ++depth) {
        if (!node_ok(h, size)) return -1;
        for (p = h + rd32(h); ; p += elen) {
            if (p + 16 > h + rd32(h + 4)) return -1;
            ef = rd16(p + 12);
            elen = rd16(p + 8);
            if (elen < 16 || p + elen > h + rd32(h + 4)) return -1;
            if (!(ef & 2)) {
                k = p + 16;
                if (rd16(p + 10) < 0x42) return -1;
                r = name_cmp(nm, n, k + 0x42, k[0x40]);
                if (r > 0 || (!r && k[0x41] != ns)) continue;
                if (!r) { *ref = rd64(p); return 0; }
            }
            if (!(ef & 1)) {
                ins_k = cur;
                ins_off = (ofs_u32)(p - h);
                return 1;
            }
            cur = block_of(rd64(p + elen - 8));
            if (load_block(d, cur)) return -1;
            h = idx + 0x18;
            size = isize - 0x18;
            break;
        }
    }
    return -1;
}

/* directory d's $INDEX_ROOT from rootv (root_len bytes: it may have grown
   or shrunk; the record's attributes after it move) */
static int root_store(ofs_u32 d)
{
    unsigned at;
    int bad;
    ofs_u8 *a;
    ofs_u32 used, olen, nlen;
    if (rec_load(d, wrec)) return -1;
    for (at = FIRST_ATTR(wrec, &bad); at; at = NEXT_ATTR(wrec, at, &bad)) {
        a = wrec + at;
        if (rd32(a) != T_IROOT || a[8] || !name_is(a, 1)) continue;
        used = rd32(wrec + 0x18);
        olen = rd32(a + 4);
        nlen = (rd16(a + 0x14) + root_len + 7) & ~7UL;
        if (used - olen + nlen > rd32(wrec + 0x1C) || used - olen + nlen > rs) return -1;
        memmove(a + nlen, a + olen, used - at - olen);
        wr32(a + 4, nlen);
        wr32(a + 0x10, root_len);
        wr32(wrec + 0x18, used - olen + nlen);
        memcpy(a + rd16(a + 0x14), rootv, root_len);
        return rec_write(d, wrec);
    }
    return -1;
}

/* the index node k (NONE: the root) of directory d back to the disk */
static int node_write(ofs_u32 d, ofs_u32 k)
{
    if (k == NONE) return root_store(d);
    if (idx_dir != d || idx_k != k || seal(idx, (unsigned)isize)) return -1;
    return data_put(&iar, (ofs_u32)((ofs_u64)k * isize >> 9), (unsigned)(isize / 512), wbuf);
}

/* entry p (elen bytes) out of the leaf node h (k, NONE: the root) */
static int entry_remove(ofs_u32 d, ofs_u32 k, ofs_u8 *h, ofs_u8 *p, ofs_u32 elen)
{
    ofs_u32 used = rd32(h + 4);
    memmove(p, p + elen, (size_t)(h + used - (p + elen)));
    wr32(h + 4, used - elen);
    if (k == NONE) {
        wr32(h + 8, rd32(h + 8) - elen);
        root_len -= elen;
    }
    if (!node_write(d, k)) return 0;
    root_dir = idx_dir = NONE;           /* read again as it is on the disk */
    return -1;
}

/* the entry in ent (elen bytes) into the leaf node lookup found (ins_k,
   ins_off) of directory d, where it has room */
static int entry_insert(ofs_u32 d, ofs_u32 elen)
{
    ofs_u8 *h = ins_k == NONE ? rootv + 16 : idx + 0x18;
    ofs_u32 used = rd32(h + 4);
    if (ins_k == NONE ? root_len + elen > sizeof(rootv) : used + elen > rd32(h + 8)) return -1;
    if (ins_k != NONE && (idx_dir != d || idx_k != ins_k)) return -1;
    memmove(h + ins_off + elen, h + ins_off, used - ins_off);
    memcpy(h + ins_off, ent, elen);
    wr32(h + 4, used + elen);
    if (ins_k == NONE) {
        wr32(h + 8, rd32(h + 8) + elen);
        root_len += elen;
    }
    if (!node_write(d, ins_k)) return 0;
    root_dir = idx_dir = NONE;
    return -1;
}

/* record b has the $FILE_NAME (parent d, name, name space) itself */
static int fname_in(const ofs_u8 *b, ofs_u32 d, const ofs_u8 *nm, unsigned n, unsigned ns)
{
    const ofs_u8 *a, *v;
    unsigned at;
    int bad;
    for (at = FIRST_ATTR(b, &bad); at; at = NEXT_ATTR(b, at, &bad)) {
        a = b + at;
        if (rd32(a) != T_FNAME || a[8] || rd32(a + 0x10) < 0x42) continue;
        v = a + rd16(a + 0x14);
        if ((ofs_u32)rd64(v) == d && !(rd64(v) >> 32 & 0xFFFF) && v[0x40] == n && v[0x41] == ns &&
            !memcmp(v + 0x42, nm, 2UL * n)) return 1;
    }
    return 0;
}

/* record no (in rec2) has the $FILE_NAME, in itself or an extension record */
static int has_fname(ofs_u32 no, ofs_u32 d, const ofs_u8 *nm, unsigned n, unsigned ns)
{
    const ofs_u8 *l, *e;
    unsigned p;
    if (fname_in(rec2, d, nm, n, ns)) return 1;
    if ((l = list_of(rec2)) == 0 || read_list(l)) return 0;
    for (p = 0; p + 0x1A <= alen; p += rd16(e + 4)) {
        e = alist + p;
        if (rd16(e + 4) < 0x1A || p + rd16(e + 4) > alen) break;
        if (rd32(e) != T_FNAME || (ofs_u32)rd64(e + 0x10) == no) continue;
        if (!rec_load((ofs_u32)rd64(e + 0x10), rec3) && fname_in(rec3, d, nm, n, ns)) return 1;
    }
    return 0;
}

/* the sizes of record b's unnamed $DATA in the record itself: 1 and
   *size, *alloc (as an index entry repeats them), else 0 */
static int data_size(const ofs_u8 *b, ofs_u64 *size, ofs_u64 *alloc)
{
    unsigned at;
    int bad;
    const ofs_u8 *a;
    for (at = FIRST_ATTR(b, &bad); at; at = NEXT_ATTR(b, at, &bad)) {
        a = b + at;
        if (rd32(a) != T_DATA || a[9]) continue;
        if (!a[8]) { *size = rd32(a + 0x10); *alloc = (*size + 7) & ~(ofs_u64)7; return 1; }
        if (!rd64(a + 0x10)) { *size = rd64(a + 0x30); *alloc = rd64(a + 0x28); return 1; }
    }
    return 0;
}

/* an entry (not the last) p of directory d's index node h (k, NONE: the
   root): 1 when the repair took it out (the next one is at p now) */
static int entry_check(ofs_u32 d, ofs_u32 k, ofs_u8 *h, ofs_u8 *p, const char *where)
{
    ofs_u8 *key = p + 16;
    ofs_u64 ref = rd64(p), size, alloc;
    ofs_u32 no = (ofs_u32)ref;
    unsigned n, seq = (unsigned)(ref >> 48);
    int r, out = 0;
    const char *what = 0;
    if (rd16(p + 10) < 0x42 || 0x42 + 2UL * key[0x40] > rd16(p + 10) || 16UL + rd16(p + 10) > rd16(p + 8)) {
        report(OFS_NTFSCHK_ERROR, "Directory %lu %s: an entry's key is damaged", (unsigned long)d, where);
        return 0;
    }
    n = key[0x40];
    if (have_last && name_cmp(last, last_len, key + 0x42, n) >= 0)
        report(OFS_NTFSCHK_ERROR, "Directory %lu %s: \"%s\" is not in order after \"%s\"", (unsigned long)d, where,
               name_of(key + 0x42, n, nm1), name_of(last, last_len, nm2));
    memcpy(last, key + 0x42, 2 * n);
    last_len = n;
    have_last = 1;
    if (no < 16 && !(ref >> 32 & 0xFFFF)) return 0;     /* the system files */
    name_of(key + 0x42, n, nm1);
    r = ref >> 32 & 0xFFFF ? 1 : rec_load(no, rec2);
    if (r) {
        report(OFS_NTFSCHK_ERROR, "Directory %lu: \"%s\" names record %lu, %s", (unsigned long)d, nm1,
               (unsigned long)no, r > 0 ? "not in use" : "a damaged one");
        if (r > 0) out = 1;
    } else if (rd16(rec2 + 0x10) != seq) {
        report(OFS_NTFSCHK_ERROR, "Directory %lu: \"%s\" names record %lu with sequence number %u, it has %u",
               (unsigned long)d, nm1, (unsigned long)no, seq, (unsigned)rd16(rec2 + 0x10));
        if (!has_fname(no, d, key + 0x42, n, key[0x41])) out = 1;
        else if (fixing()) {
            wr16(p + 6, rd16(rec2 + 0x10));
            if (!node_write(d, k)) report(OFS_NTFSCHK_FIXED, "the sequence number set");
        }
    } else if (!has_fname(no, d, key + 0x42, n, key[0x41])) {
        report(OFS_NTFSCHK_ERROR, "Directory %lu: record %lu has no $FILE_NAME \"%s\"", (unsigned long)d,
               (unsigned long)no, nm1);
        out = 1;
    } else if (!(rd16(rec2 + 0x16) & 2) && data_size(rec2, &size, &alloc) && size != rd64(key + 0x30)) {
        report(OFS_NTFSCHK_ERROR, "Directory %lu: the entry \"%s\" has the size %lu, the file %lu", (unsigned long)d,
               nm1, (unsigned long)rd64(key + 0x30), (unsigned long)size);
        if (fixing()) {
            wr64(key + 0x28, alloc);
            wr64(key + 0x30, size);
            if (!node_write(d, k)) report(OFS_NTFSCHK_FIXED, "the size set");
        }
    }
    if (!out || !fixing()) return 0;
    if (h[12] & 1) what = "not taken out: a node with children";
    else if (entry_remove(d, k, h, p, rd16(p + 8))) what = "not taken out: a write error";
    if (what) {
        report(OFS_NTFSCHK_INFO, "  (%s)", what);
        return 0;
    }
    report(OFS_NTFSCHK_FIXED, "the entry taken out");
    return 1;
}

/* the bit of index block k in directory d's index $BITMAP (in dbm) set or cleared */
static void dbm_put(ofs_u32 d, ofs_u32 k, int on, struct attr *o)
{
    int r;
    if (on) dbm[k >> 3] |= (ofs_u8)(1 << (k & 7));
    else dbm[k >> 3] &= (ofs_u8)~(1 << (k & 7));
    if (o->resident) r = o->vlen == dbm_len ? res_store(d, T_BITMAP, 1, dbm, dbm_len) : -1;
    else r = data_put(&dbmr, k >> 12, 1, dbm + (k >> 12 << 9));
    if (!r) report(OFS_NTFSCHK_FIXED, "the bit %s", on ? "set" : "cleared");
}

/* the whole index of directory d, in order */
static void dir_walk(ofs_u32 d)
{
    struct { ofs_u32 k; ofs_u32 pos; int down; } st[MAXDEPTH + 1];
    struct attr o;
    ofs_u8 *h, *p;
    ofs_u32 ef, elen, k, nblk, i;
    ofs_u64 vcn;
    char where[24];
    int sp = 0, r;
    if ((r = load_dir(d)) != 0) {
        report(OFS_NTFSCHK_ERROR, "Directory %lu: its $INDEX_ROOT is damaged", (unsigned long)d);
        return;
    }
    if (rd32(rootv + 8) != isize)
        report(OFS_NTFSCHK_ERROR, "Directory %lu: index blocks of %lu bytes, the volume's are %lu", (unsigned long)d,
               (unsigned long)rd32(rootv + 8), (unsigned long)isize);
    /* the index $BITMAP */
    memset(&o, 0, sizeof(o));
    o.rs = &dbmr;
    o.val = dbm;
    o.vmax = sizeof(dbm);
    dbm_len = 0;
    if (collect(d, T_BITMAP, 1, &o) == 0) {
        if (o.resident) dbm_len = o.vlen < sizeof(dbm) ? o.vlen : sizeof(dbm);
        else if (!o.over) {
            dbm_len = o.size < sizeof(dbm) ? (ofs_u32)o.size : sizeof(dbm);
            if (data_read(&dbmr, 0, (unsigned)((dbm_len + 511) / 512), dbm)) dbm_len = 0;
        }
    }
    if (ia_size && !dbm_len)
        report(OFS_NTFSCHK_ERROR, "Directory %lu: index blocks, but no index $BITMAP", (unsigned long)d);
    memset(seen, 0, sizeof(seen));
    have_last = 0;
    st[0].k = NONE;
    st[0].pos = rd32(rootv + 16);
    st[0].down = 0;
    if (!node_ok(rootv + 16, root_len - 16)) {
        report(OFS_NTFSCHK_ERROR, "Directory %lu root: the index node header is damaged", (unsigned long)d);
        return;
    }
    while (sp >= 0) {
        if (st[sp].k == NONE) {
            if (load_dir(d)) break;
            h = rootv + 16;
            strcpy(where, "root");
        } else {
            if (load_block(d, st[sp].k)) { --sp; continue; }   /* read once before */
            h = idx + 0x18;
            sprintf(where, "block %lu", (unsigned long)st[sp].k);
        }
        p = h + st[sp].pos;
        if (p + 16 > h + rd32(h + 4)) {
            report(OFS_NTFSCHK_ERROR, "Directory %lu %s: no last entry", (unsigned long)d, where);
            --sp;
            continue;
        }
        ef = rd16(p + 12);
        elen = rd16(p + 8);
        if (elen < 16 || p + elen > h + rd32(h + 4) || ((ef & 1) && elen < 24)) {
            report(OFS_NTFSCHK_ERROR, "Directory %lu %s: an entry of length %lu", (unsigned long)d, where,
                   (unsigned long)elen);
            --sp;
            continue;
        }
        if (!st[sp].down) {
            st[sp].down = 1;
            if (!(ef & 1) != !(h[12] & 1))
                report(OFS_NTFSCHK_ERROR, "Directory %lu %s: an entry with%s a child in a node with%s",
                       (unsigned long)d, where, ef & 1 ? "" : "out", h[12] & 1 ? "" : "out");
            if (ef & 1) {
                vcn = rd64(p + elen - 8);
                k = block_of(vcn);
                if (sp == MAXDEPTH || (ofs_u64)(k + 1) * isize > ia_size)
                    report(OFS_NTFSCHK_ERROR, "Directory %lu %s: the child VCN %lu is past the allocation",
                           (unsigned long)d, where, (unsigned long)vcn);
                else if (k < SEENMAX && seen[k >> 3] >> (k & 7) & 1)
                    report(OFS_NTFSCHK_ERROR, "Directory %lu: block %lu is reached twice", (unsigned long)d,
                           (unsigned long)k);
                else {
                    if (k < SEENMAX) seen[k >> 3] |= (ofs_u8)(1 << (k & 7));
                    if (!(k >> 3 < dbm_len && dbm[k >> 3] >> (k & 7) & 1)) {
                        report(OFS_NTFSCHK_ERROR, "Directory %lu: block %lu is not in use by the index $BITMAP",
                               (unsigned long)d, (unsigned long)k);
                        if (fixing() && k >> 3 < dbm_len) dbm_put(d, k, 1, &o);
                    }
                    r = load_block(d, k);
                    if (r)
                        report(OFS_NTFSCHK_ERROR, "Directory %lu: block %lu %s", (unsigned long)d, (unsigned long)k,
                               r == -2 ? "cannot be read" : r == -3 ? "is not INDX" : r == -4 ?
                               "has a damaged update sequence" : "is outside the allocation");
                    else if (rd64(idx + 0x10) != vcn)
                        report(OFS_NTFSCHK_ERROR, "Directory %lu: block %lu has the VCN %lu, not %lu",
                               (unsigned long)d, (unsigned long)k, (unsigned long)rd64(idx + 0x10),
                               (unsigned long)vcn);
                    else if (!node_ok(idx + 0x18, isize - 0x18))
                        report(OFS_NTFSCHK_ERROR, "Directory %lu block %lu: the index node header is damaged",
                               (unsigned long)d, (unsigned long)k);
                    else {
                        ++sp;
                        st[sp].k = k;
                        st[sp].pos = rd32(idx + 0x18);
                        st[sp].down = 0;
                        continue;
                    }
                }
            }
        }
        if (ef & 2) { --sp; continue; }
        if (entry_check(d, st[sp].k, h, p, where)) {
            st[sp].down = 0;            /* the next entry is where it was */
            if (st[sp].k != NONE && load_block(d, st[sp].k)) --sp;
            else if (st[sp].k == NONE && load_dir(d)) break;
            continue;
        }
        st[sp].pos += elen;
        st[sp].down = 0;
    }
    /* blocks in use that no entry reaches */
    nblk = (ofs_u32)(ia_size / isize);
    for (i = 0; i < nblk && i < SEENMAX && i >> 3 < dbm_len; ++i)
        if (dbm[i >> 3] >> (i & 7) & 1 && !(seen[i >> 3] >> (i & 7) & 1)) {
            report(OFS_NTFSCHK_ERROR, "Directory %lu: block %lu is in use, no entry reaches it", (unsigned long)d,
                   (unsigned long)i);
            if (fixing()) dbm_put(d, i, 0, &o);
        }
}

/* ---- records ---- */

/* the clusters lcn .. lcn+len-1 used by record no: marked in the window */
static void mark_run(ofs_u32 no, ofs_u32 lcn, ofs_u32 len)
{
    ofs_u32 c = lcn > lo ? lcn : lo, end = lcn + len < hi ? lcn + len : hi, from = NONE;
    for (; c < end; ++c) {
        if (C->mark(C->ctx, c - lo)) {
            ++C->cross;
            if (from == NONE) from = c;
        } else if (from != NONE) {
            if (++ncross <= MAXRANGE)
                report(OFS_NTFSCHK_ERROR, "Clusters %lu-%lu are used twice, again by record %lu",
                       (unsigned long)from, (unsigned long)(c - 1), (unsigned long)no);
            from = NONE;
        }
    }
    if (from != NONE && ++ncross <= MAXRANGE)
        report(OFS_NTFSCHK_ERROR, "Clusters %lu-%lu are used twice, again by record %lu", (unsigned long)from,
               (unsigned long)(end - 1), (unsigned long)no);
}

/* a non-resident attribute a of record no (base: its base record, 0 itself) */
static int nonres_check(ofs_u32 no, ofs_u32 base, int listed, ofs_u8 *a)
{
    struct rit it;
    struct run r;
    ofs_u64 n = 0, lowest = rd64(a + 0x10), highest = rd64(a + 0x18), alloc, size, init;
    unsigned long type = (unsigned long)rd32(a);
    int k, dirty = 0;
    rit_start(&it, a);
    while ((k = rit_next(&it, &r)) > 0) {
        n += r.len;
        if (r.lcn != NONE) mark_run(no, r.lcn, r.len);
    }
    if (k < 0 || it.out) damaged = 1;    /* clusters of it are not known */
    if (!first) return 0;
    if (k < 0) report(OFS_NTFSCHK_ERROR, "Record %lu attribute %#lx: its runlist is damaged", (unsigned long)no, type);
    if (it.out)
        report(OFS_NTFSCHK_ERROR, "Record %lu attribute %#lx: %u runs past the end of the volume", (unsigned long)no,
               type, it.out);
    if (n && highest != lowest + n - 1)
        report(OFS_NTFSCHK_ERROR, "Record %lu attribute %#lx: its runs end at VCN %lu, the highest VCN is %lu",
               (unsigned long)no, type, (unsigned long)(lowest + n - 1), (unsigned long)highest);
    if (lowest) return 0;
    alloc = rd64(a + 0x28);
    size = rd64(a + 0x30);
    init = rd64(a + 0x38);
    /* in one extent: allocated = its clusters (compressed ones by units) */
    if (!base && !listed && !(rd16(a + 0x0C) & 0xFF) && alloc != (highest + 1) * cb && k >= 0) {
        report(OFS_NTFSCHK_ERROR, "Record %lu attribute %#lx: %lu bytes allocated, the highest VCN %lu",
               (unsigned long)no, type, (unsigned long)alloc, (unsigned long)highest);
        if (fixing() && (highest + 1) * cb >= size) {
            alloc = (highest + 1) * cb;
            wr64(a + 0x28, alloc);
            report(OFS_NTFSCHK_FIXED, "the allocated size set");
            dirty = 1;
        }
    }
    if (size > alloc || init > size) {
        report(OFS_NTFSCHK_ERROR, "Record %lu attribute %#lx: sizes %lu (allocated), %lu, %lu (initialized)",
               (unsigned long)no, type, (unsigned long)alloc, (unsigned long)size, (unsigned long)init);
        if (fixing() && size <= alloc) {
            wr64(a + 0x38, size);
            report(OFS_NTFSCHK_FIXED, "the initialized size set");
            dirty = 1;
        }
    }
    return dirty;
}

/* list entries e and g are of one attribute (type and name) */
static int same_attr(const ofs_u8 *e, const ofs_u8 *g)
{
    return rd32(e) == rd32(g) && e[6] == g[6] && !memcmp(e + e[7], g + g[7], 2UL * e[6]);
}

/* the attributes of base record no in its list (alist), over all their
   extents: the allocated size against the highest VCN of the last one */
static void extents_check(ofs_u32 no)
{
    const ofs_u8 *e, *g = 0, *a;
    ofs_u64 alloc = 0, highest = 0;
    unsigned p = 0, at;
    int bad, nonres = 0, comp = 0, end;
    for (;;) {
        e = alist + p;
        end = p + 0x1A > alen || rd16(e + 4) < 0x1A || p + rd16(e + 4) > alen;
        if (g && (end || !same_attr(e, g))) {
            if (nonres && !comp && alloc != (highest + 1) * cb)
                report(OFS_NTFSCHK_ERROR, "Record %lu attribute %#lx: %lu bytes allocated, the highest VCN %lu",
                       (unsigned long)no, (unsigned long)rd32(g), (unsigned long)alloc, (unsigned long)highest);
            g = 0;
            nonres = comp = 0;
        }
        if (end) break;
        if (!g) g = e;
        if (!rec_load((ofs_u32)rd64(e + 0x10), rec3))
            for (at = FIRST_ATTR(rec3, &bad); at; at = NEXT_ATTR(rec3, at, &bad)) {
                a = rec3 + at;
                if (rd32(a) != rd32(e) || a[9] != e[6] || memcmp(a + rd16(a + 0x0A), e + e[7], 2UL * e[6]))
                    continue;
                if (!a[8]) break;
                if (rd64(a + 0x10) != rd64(e + 8)) continue;
                if (!rd64(a + 0x10)) {
                    nonres = 1;
                    alloc = rd64(a + 0x28);
                    comp = (rd16(a + 0x0C) & 0xFF) != 0;
                }
                highest = rd64(a + 0x18);   /* the list is in VCN order */
                break;
            }
        p += rd16(e + 4);
    }
}

/* the entry of the $FILE_NAME v (len bytes) of base record no into its
   directory d, where lookup found its place (rec: the record) */
static void fname_insert(ofs_u32 no, ofs_u32 owner, ofs_u32 d, const ofs_u8 *v, ofs_u32 len)
{
    ofs_u32 elen = (16 + len + 7) & ~7UL;
    ofs_u64 size, alloc;
    if (owner != no || 16 + len > sizeof(ent)) {
        report(OFS_NTFSCHK_INFO, "  (no entry made: the name is in an extension record)");
        return;
    }
    memset(ent, 0, sizeof(ent));
    wr64(ent, (ofs_u64)no | (ofs_u64)rd16(rec + 0x10) << 48);
    wr16(ent + 8, (ofs_u16)elen);
    wr16(ent + 10, (ofs_u16)len);
    memcpy(ent + 16, v, len);
    if (!(rd16(rec + 0x16) & 2) && data_size(rec, &size, &alloc)) {
        wr64(ent + 16 + 0x28, alloc);
        wr64(ent + 16 + 0x30, size);
    }
    if (entry_insert(d, elen)) report(OFS_NTFSCHK_INFO, "  (no entry made: no room in its index node)");
    else report(OFS_NTFSCHK_FIXED, "the entry made");
}

/* every $FILE_NAME of record no has its entry in its directory */
static void fname_check(ofs_u32 no, ofs_u32 owner, const ofs_u8 *a)
{
    const ofs_u8 *v = a + rd16(a + 0x14);
    ofs_u32 d = (ofs_u32)rd64(v);
    ofs_u64 ref;
    int r;
    if (rd32(a + 0x10) < 0x42 || 0x42 + 2UL * v[0x40] > rd32(a + 0x10)) {
        report(OFS_NTFSCHK_ERROR, "Record %lu: a $FILE_NAME is damaged", (unsigned long)no);
        return;
    }
    name_of(v + 0x42, v[0x40], nm2);
    r = lookup(d, v + 0x42, v[0x40], v[0x41], &ref);
    if (r == 2)
        report(OFS_NTFSCHK_ERROR, "Record %lu (\"%s\"): its directory, record %lu, is no directory",
               (unsigned long)no, nm2, (unsigned long)d);
    else if (r == 1) {
        report(OFS_NTFSCHK_ERROR, "Record %lu: no entry of directory %lu names \"%s\"", (unsigned long)no,
               (unsigned long)d, nm2);
        if (fixing()) fname_insert(no, owner, d, v, rd32(a + 0x10));
    }
    else if (!r && (ofs_u32)ref != owner)
        report(OFS_NTFSCHK_ERROR, "Record %lu: \"%s\" in directory %lu names record %lu", (unsigned long)no, nm2,
               (unsigned long)d, (unsigned long)(ofs_u32)ref);
}

/* record no's bit in $MFT's $BITMAP */
static void mbm_put(ofs_u32 no, int on)
{
    int r;
    if (mbm_res) {
        if (on) mbmv[no >> 3] |= (ofs_u8)(1 << (no & 7));
        else mbmv[no >> 3] &= (ofs_u8)~(1 << (no & 7));
        r = res_store(0, T_BITMAP, 0, mbmv, mbm_len);
    } else r = bits_put(&mbmr, mbm_size, no, 1, on, &mbc);
    if (!r) report(OFS_NTFSCHK_FIXED, "the bit %s", on ? "set" : "cleared");
}

static void record_check(ofs_u32 no)
{
    const ofs_u8 *a, *l;
    ofs_u32 base;
    unsigned at;
    int r, bad, inbm, root = 0, dirty = 0;
    if ((r = rec_raw(no, rec)) != 0) {
        damaged = 1;
        if (first)
            report(OFS_NTFSCHK_ERROR, "Record %lu %s", (unsigned long)no,
                   r == -2 ? "cannot be read" : "is outside $MFT's runs");
        return;
    }
    inbm = mbm_bit(no);
    if (memcmp(rec, "FILE", 4) || !(rd16(rec + 0x16) & 1)) {
        if (first && inbm && no >= 24) {
            report(OFS_NTFSCHK_ERROR, "Record %lu is not in use, its bit in $MFT's $BITMAP is on", (unsigned long)no);
            if (fixing()) mbm_put(no, 0);
        }
        return;
    }
    if (fixup(rec, (unsigned)rs)) {
        damaged = 1;
        if (first) report(OFS_NTFSCHK_ERROR, "Record %lu: its update sequence is damaged", (unsigned long)no);
        return;
    }
    if (rd32(rec + 0x18) > rs || rd16(rec + 0x14) + 8UL > rd32(rec + 0x18)) {
        damaged = 1;
        if (first) report(OFS_NTFSCHK_ERROR, "Record %lu: its header is damaged", (unsigned long)no);
        return;
    }
    base = (ofs_u32)rd64(rec + 0x20);
    if (first) {
        ++C->records;
        if (!inbm) {
            report(OFS_NTFSCHK_ERROR, "Record %lu is in use, its bit in $MFT's $BITMAP is off", (unsigned long)no);
            if (fixing()) mbm_put(no, 1);
        }
        if (!base && no >= 16) {
            if (rd16(rec + 0x16) & 2) ++C->dirs;
            else ++C->files;
        }
    }
    l = list_of(rec);
    for (at = FIRST_ATTR(rec, &bad); at; at = NEXT_ATTR(rec, at, &bad)) {
        a = rec + at;
        if (a[8]) dirty |= nonres_check(no, base, l != 0, rec + at);
        else if (first && rd32(a) == T_FNAME && no >= 16) fname_check(no, base ? base : no, a);
        else if (rd32(a) == T_IROOT && name_is(a, 1) && !base) root = 1;
    }
    if (bad) damaged = 1;
    if (bad && first) report(OFS_NTFSCHK_ERROR, "Record %lu: an attribute is damaged", (unsigned long)no);
    if (dirty && rec_write(no, rec)) report(OFS_NTFSCHK_ERROR, "Record %lu cannot be written", (unsigned long)no);
    if (!first) return;
    if (l && !base) {
        if (read_list(l)) report(OFS_NTFSCHK_ERROR, "Record %lu: its attribute list cannot be read", (unsigned long)no);
        else extents_check(no);
    }
    if (root) dir_walk(no);
}

/* the window's clusters against $Bitmap */
static void flush_range(int kind)
{
    int shown_now;
    if (!range_len[kind]) return;
    shown_now = ++nranges[kind] <= MAXRANGE;
    if (shown_now)
        report(OFS_NTFSCHK_ERROR, kind ? "Clusters %lu-%lu are used, but free in $Bitmap"
                                       : "Clusters %lu-%lu are set in $Bitmap, but used by nothing",
               (unsigned long)range_start[kind], (unsigned long)(range_start[kind] + range_len[kind] - 1));
    else ++C->errors;
    if (wr && (kind || !damaged) && !bits_put(&bmr, bm_size, range_start[kind], range_len[kind], kind, &bmc)) {
        if (shown_now) report(OFS_NTFSCHK_FIXED, kind ? "marked used" : "marked free");
        else ++C->fixed;
    } else if (wr && !kind && shown_now)
        report(OFS_NTFSCHK_INFO, "  (not freed: a record could not be read, they may be its)");
    range_len[kind] = 0;
}

static void compare(void)
{
    ofs_u32 c;
    int used, marked, kind;
    for (c = lo; c < hi; ++c) {
        used = bm_bit(c);
        marked = C->mark(C->ctx, c - lo);
        if (used) ++C->used;
        else ++C->free;
        if (used == marked) {
            flush_range(0);
            flush_range(1);
            continue;
        }
        kind = marked;
        if (kind) ++C->unmarked;
        else ++C->lost;
        flush_range(!kind);
        if (range_len[kind] && range_start[kind] + range_len[kind] == c) ++range_len[kind];
        else { flush_range(kind); range_start[kind] = c; range_len[kind] = 1; }
    }
    flush_range(0);
    flush_range(1);
}

/* ---- the volume ---- */

/* Windows hibernated on the volume: hiberfil.sys in the root begins with
   "hibr" or "wake" (as ntfs-3g's check takes it) */
static int hibernated(void)
{
    static const char name[] = "hiberfil.sys";
    static const unsigned ns[4] = { 1, 3, 2, 3 };
    ofs_u8 nm[24];
    struct attr o;
    ofs_u64 ref;
    unsigned i, j;
    for (j = 0; j < 4; ++j) {
        for (i = 0; i < 12; ++i)
            wr16(nm + 2 * i, (ofs_u16)(j < 2 ? name[i] : name[i] >= 'a' && name[i] <= 'z' ? name[i] - 32 : name[i]));
        if (lookup(OFS_NTFS_ROOT, nm, 12, ns[j], &ref)) continue;
        memset(&o, 0, sizeof(o));
        o.rs = &tmpr;
        if (collect((ofs_u32)ref, T_DATA, 0, &o) || o.resident || o.over || data_read(&tmpr, 0, 1, rec2)) return 0;
        for (i = 0; i < 4; ++i) rec2[i] = (ofs_u8)(rec2[i] | 0x20);
        return !memcmp(rec2, "hibr", 4) || !memcmp(rec2, "wake", 4);
    }
    return 0;
}

/* repairing allowed: NTFS 3.x, not hibernated, $LogFile's runs known */
static void repair_setup(void)
{
    struct attr o;
    const char *why = 0;
    memset(&o, 0, sizeof(o));
    o.rs = &logr;
    if (C->major != 3) why = "an NTFS other than 3.x";
    else if (hibernated()) why = "Windows is hibernated on it";
    else if (collect(2, T_DATA, 0, &o) || o.resident || o.over) why = "$LogFile is not readable";
    if (!why) return;
    wr = 0;
    report(OFS_NTFSCHK_WARN, "Not repaired: %s", why);
}

int ofs_ntfschk_run(struct ofs_ntfschk *c)
{
    struct attr o;
    const ofs_u8 *a, *l, *e;
    unsigned at, p, spc, n, i;
    ofs_u32 bps, no;
    int bad;
    ofs_s8 s;

    C = c;
    c->fixed = 0;
    wr = c->write != 0;
    log_done = damaged = 0;
    vinf_len = 0;
    c->errors = c->warnings = c->used = c->free = c->lost = c->unmarked = c->cross = 0;
    c->records = c->files = c->dirs = 0;
    c->vflags = 0;
    c->major = c->minor = 0;
    shown = ncross = 0;
    nranges[0] = nranges[1] = 0;
    range_len[0] = range_len[1] = 0;
    dshift = c->sshift ? c->sshift : 9;
    if (dshift < 9 || dshift > 12 || (1UL << dshift) > MAXS) return OFS_NTFS_ESIZE;
    dsec.lba = NOBUF;
    upc[0].blk = upc[1].blk = bmc.blk = mbc.blk = NONE;
    up_next = 0;
    root_dir = idx_dir = NONE;
    bm_ok = up_ok = mbm_ok = mbm_res = 0;
    if (c->read(c->dev, c->start, boot)) return OFS_NTFS_EIO;
    if (memcmp(boot + 3, "NTFS    ", 8)) return OFS_NTFS_EBAD;
    bps = rd16(boot + 0x0B);
    spc = boot[0x0D];
    if (spc > 0x80) spc = 256 - spc > 15 ? 0 : 1u << (256 - spc);
    if (bps != 1UL << dshift || !spc || (spc & (spc - 1))) return OFS_NTFS_ESIZE;
    cb = bps * spc;
    for (cshift = 0; (512UL << cshift) < cb; ++cshift)
        ;
    totsec = rd64(boot + 0x28);
    if (totsec / spc > 0xFFFFFFFFUL || !totsec) return OFS_NTFS_ESIZE;
    nclu = (ofs_u32)(totsec / spc);
    s = (ofs_s8)boot[0x40];
    rs = s < 0 ? (s < -31 ? 0 : 1UL << -s) : (ofs_u32)s * cb;
    s = (ofs_s8)boot[0x44];
    isize = s < 0 ? (s < -31 ? 0 : 1UL << -s) : (ofs_u32)s * cb;
    if (rs < 512 || rs > MAXREC || (rs & (rs - 1)) || isize < 512 || isize > MAXREC || (isize & (isize - 1)))
        return OFS_NTFS_ESIZE;
    if (rd64(boot + 0x30) >= nclu || rd64(boot + 0x38) >= nclu) return OFS_NTFS_EBAD;
    mft_lcn = (ofs_u32)rd64(boot + 0x30);
    mirr_lcn = (ofs_u32)rd64(boot + 0x38);
    c->clusters = nclu;
    c->cluster_size = cb;
    if (boot[510] != 0x55 || boot[511] != 0xAA)
        report(OFS_NTFSCHK_ERROR, "The boot sector has no signature 55AA");

    /* $MFT: record 0 where the boot sector says, then its runs */
    mftr.n = 1;
    mftr.r[0].vcn = 0;
    mftr.r[0].len = (rs + cb - 1) / cb;
    mftr.r[0].lcn = mft_lcn;
    nrec = 1;
    if (rec_load(0, rec)) return OFS_NTFS_EBAD;
    mftr.n = 0;
    for (at = FIRST_ATTR(rec, &bad); at; at = NEXT_ATTR(rec, at, &bad)) {
        a = rec + at;
        if (rd32(a) == T_DATA && !a[9] && a[8] && !rd64(a + 0x10)) {
            memset(&o, 0, sizeof(o));
            o.rs = &mftr;
            add_attr(&o, a);
            if (o.over) report(OFS_NTFSCHK_ERROR, "$MFT has more runs than are checked (%u)", (unsigned)OFS_NTFSCHK_MFTRUNS);
            nrec = (ofs_u32)(o.size / rs);
        }
    }
    if (!mftr.n || !nrec) return OFS_NTFS_EBAD;
    /* further extents of $MFT's $DATA */
    if ((l = list_of(rec)) != 0) {
        if (read_list(l)) report(OFS_NTFSCHK_ERROR, "$MFT's attribute list cannot be read");
        else for (p = 0; p + 0x1A <= alen; p += rd16(e + 4)) {
            e = alist + p;
            if (rd16(e + 4) < 0x1A || p + rd16(e + 4) > alen) break;
            if (rd32(e) != T_DATA || e[6] || !rd64(e + 8) || !(no = (ofs_u32)rd64(e + 0x10))) continue;
            if (rec_load(no, rec3)) {
                report(OFS_NTFSCHK_ERROR, "$MFT's extension record %lu cannot be read", (unsigned long)no);
                continue;
            }
            for (at = FIRST_ATTR(rec3, &bad); at; at = NEXT_ATTR(rec3, at, &bad)) {
                a = rec3 + at;
                if (rd32(a) == T_DATA && !a[9] && a[8] && rd64(a + 0x10) == rd64(e + 8)) {
                    memset(&o, 0, sizeof(o));
                    o.rs = &mftr;
                    add_attr(&o, a);
                    if (o.over) report(OFS_NTFSCHK_ERROR, "$MFT has more runs than are checked (%u)", (unsigned)OFS_NTFSCHK_MFTRUNS);
                }
            }
        }
    }
    /* $MFT's $BITMAP, $Bitmap, $UpCase, $Volume */
    memset(&o, 0, sizeof(o));
    o.rs = &mbmr;
    o.val = mbmv;
    o.vmax = sizeof(mbmv);
    if (collect(0, T_BITMAP, 0, &o) || o.over)
        report(OFS_NTFSCHK_ERROR, "$MFT has no readable $BITMAP");
    else {
        mbm_ok = 1;
        mbm_res = o.resident;
        mbm_len = o.vlen;
        mbm_size = o.size;
        if (o.size * 8 < nrec) report(OFS_NTFSCHK_ERROR, "$MFT's $BITMAP is too short for its records");
    }
    memset(&o, 0, sizeof(o));
    o.rs = &bmr;
    if (collect(6, T_DATA, 0, &o) || o.resident || o.over)
        report(OFS_NTFSCHK_ERROR, "No readable $Bitmap");
    else {
        bm_ok = 1;
        bm_size = o.size;
        if (o.size * 8 < nclu) report(OFS_NTFSCHK_ERROR, "$Bitmap is too short for the volume's clusters");
    }
    memset(&o, 0, sizeof(o));
    o.rs = &upr;
    if (collect(10, T_DATA, 0, &o) || o.resident || o.over || o.size < 131072UL)
        report(OFS_NTFSCHK_ERROR, "No readable $UpCase: names compared by Unicode's upper case");
    else up_ok = 1;
    memset(&o, 0, sizeof(o));
    o.val = vinf;
    o.vmax = sizeof(vinf);
    if (collect(3, T_VOLINF, 0, &o) || !o.resident || o.vlen < 12)
        report(OFS_NTFSCHK_ERROR, "$Volume has no $VOLUME_INFORMATION");
    else {
        c->major = vinf[8];
        c->minor = vinf[9];
        c->vflags = rd16(vinf + 10);
        vinf_len = o.vlen;
        report(OFS_NTFSCHK_INFO, "NTFS %u.%u, %lu clusters of %lu bytes, %lu MFT records", (unsigned)c->major,
               (unsigned)c->minor, (unsigned long)nclu, (unsigned long)cb, (unsigned long)nrec);
        if (c->vflags & 1) report(OFS_NTFSCHK_WARN, "The volume is marked dirty");
    }
    if (wr) repair_setup();

    /* the backup boot sector and $MFTMirr */
    bad = 0;
    if (c->read(c->dev, c->start + (ofs_lba)totsec, bak)) {
        report(OFS_NTFSCHK_WARN, "The backup boot sector cannot be read");
        bad = 1;
    } else if (memcmp(boot, bak, 1UL << dshift)) {
        report(OFS_NTFSCHK_WARN, "The backup boot sector differs from the boot sector");
        bad = 1;
    }
    if (bad && wr && !c->write(c->dev, c->start + (ofs_lba)totsec, boot))
        report(OFS_NTFSCHK_FIXED, "the backup written anew");
    n = cb <= 4 * rs ? 4 : (unsigned)(cb / rs);
    mirr_n = n < nrec ? n : (unsigned)nrec;
    mirrr.n = 1;
    mirra[0].vcn = 0;
    mirra[0].len = (n * rs + cb - 1) / cb;
    mirra[0].lcn = mirr_lcn;
    for (i = 0; i < mirr_n; ++i) {
        if (rec_raw(i, rec)) break;
        if (data_read(&mirrr, (ofs_u32)((ofs_u64)i * rs >> 9), (unsigned)(rs / 512), rec2) || memcmp(rec, rec2, rs)) {
            report(OFS_NTFSCHK_ERROR, "$MFTMirr is not the first %u records of $MFT (record %u)", n, i);
            if (wr) {
                for (i = 0; i < mirr_n; ++i)
                    if (rec_raw(i, rec) || data_put(&mirrr, (ofs_u32)((ofs_u64)i * rs >> 9), (unsigned)(rs / 512), rec))
                        break;
                if (i == mirr_n) report(OFS_NTFSCHK_FIXED, "$MFTMirr written anew");
            }
            break;
        }
    }

    /* the records, in passes of the window */
    if (!c->window) c->window = 1;
    for (lo = 0, first = 1; ; first = 0) {
        hi = nclu - lo > c->window ? lo + c->window : nclu;
        c->clear(c->ctx);
        for (no = 0; no < nrec; ++no) record_check(no);
        compare();
        if (hi >= nclu) break;
        lo = hi;
    }
    /* all repaired, or nothing wrong: the volume is clean */
    if (wr && (c->vflags & 1) && c->errors == c->fixed && vinf_len) {
        vinf[10] &= (ofs_u8)~1;
        if (!res_store(3, T_VOLINF, 0, vinf, vinf_len)) {
            c->vflags &= (ofs_u16)~1;
            report(OFS_NTFSCHK_FIXED, "The volume is no longer marked dirty");
        }
    }
    if (ncross > MAXRANGE) report(OFS_NTFSCHK_INFO, "%lu clusters are used twice in all", (unsigned long)c->cross);
    if (nranges[0] > MAXRANGE)
        report(OFS_NTFSCHK_INFO, "%lu clusters are set in $Bitmap, used by nothing, in all", (unsigned long)c->lost);
    if (nranges[1] > MAXRANGE)
        report(OFS_NTFSCHK_INFO, "%lu clusters are used, but free in $Bitmap, in all", (unsigned long)c->unmarked);
    return OFS_NTFS_OK;
}
