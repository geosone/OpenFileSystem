/* SPDX-License-Identifier: GPL-2.0-or-later */
/* NTFS reading: see include/ofs/ntfs.h.  The structures and offsets
   follow ntfs-3g's include/ntfs-3g/layout.h (GPL-2.0-or-later). */
#include <string.h>
#include "ofs/ntfs.h"

#ifdef __WATCOMC__
#include <string.h>
#define fmemcpy _fmemcpy
#define fmemset _fmemset
#else
#define fmemcpy memcpy
#define fmemset memset
#endif

#define NONE 0xFFFFFFFFUL
#define NOBUF ((ofs_lba)~(ofs_lba)0)

/* attribute types */
#define AT_STD      0x10
#define AT_LIST     0x20
#define AT_FNAME    0x30
#define AT_VNAME    0x60
#define AT_VINFO    0x70
#define AT_DATA     0x80
#define AT_IROOT    0x90
#define AT_IALLOC   0xA0
#define AT_BITMAP   0xB0
#define AT_EAINFO   0xD0
#define AT_EA       0xE0
#define AT_END      0xFFFFFFFFUL

#define F_DIR       0x10000000UL        /* $FILE_NAME flags: a directory */

static ofs_u16 rd16(const ofs_u8 *p) { return (ofs_u16)(p[0] | p[1] << 8); }
static ofs_u32 rd32(const ofs_u8 *p) { return rd16(p) | (ofs_u32)rd16(p + 2) << 16; }

/* The core counts in blocks of 512 bytes (the update sequence fixups do
   too); a device sector of 1 << sshift bytes holds 1 << (sshift - 9) of
   them.  buf holds one device sector, buf_lba its number. */

/* block lba (512 bytes) through buf */
static const ofs_u8 *sector(struct ofs_ntfs *v, ofs_lba lba)
{
    unsigned sh = v->sshift - 9;
    ofs_lba dev = lba >> sh;
    if (v->buf_lba != dev) {
        v->buf_lba = NOBUF;
        if (v->read(v->dev, v->start + dev, v->buf)) return 0;
        v->buf_lba = dev;
    }
    return v->buf + ((unsigned)(lba & ((1u << sh) - 1)) << 9);
}

/* block lba into b: straight from the device when its sectors are blocks */
static int blk_read(struct ofs_ntfs *v, ofs_lba lba, ofs_u8 OFS_FAR *b)
{
    const ofs_u8 *s;
    if (v->sshift == 9) {
        if (v->buf_lba == lba) v->buf_lba = NOBUF;
        return v->read(v->dev, v->start + lba, b) ? OFS_NTFS_EIO : OFS_NTFS_OK;
    }
    if (!(s = sector(v, lba))) return OFS_NTFS_EIO;
    fmemcpy(b, s, 512);
    return OFS_NTFS_OK;
}

/* ---- runlists ---- */

/* The run of VCN vcn in the runlist at rl (first VCN first): CF-like
   result: OK and *r, OFS_NTFS_END when not in it, EBAD when damaged. */
static int run_of(const ofs_u8 *rl, const ofs_u8 *end, ofs_u32 first, ofs_u32 vcn, struct ofs_ntfs_run *r)
{
    ofs_u32 cur = first, lcn = 0, len;
    ofs_s32 delta;
    unsigned ln, on, i;
    while (rl < end && *rl) {
        ln = *rl & 15; on = *rl >> 4;
        if (!ln || ln > 8 || on > 8 || rl + 1 + ln + on > end) return OFS_NTFS_EBAD;
        ++rl;
        len = 0;
        for (i = 0; i < ln; ++i) if (i < 4) len |= (ofs_u32)rl[i] << (8 * i);
        rl += ln;
        if (on) {
            delta = 0;
            for (i = 0; i < on && i < 4; ++i) delta |= (ofs_s32)((ofs_u32)rl[i] << (8 * i));
            if (on < 4 && (rl[on - 1] & 0x80)) delta |= (ofs_s32)(NONE << (8 * on));
            rl += on;
            lcn += (ofs_u32)delta;
        }
        if (vcn >= cur && vcn - cur < len) {
            r->vcn = cur; r->len = len; r->lcn = on ? lcn : NONE;
            return OFS_NTFS_OK;
        }
        cur += len;
    }
    return OFS_NTFS_END;
}

/* the run of vcn in the non-resident attribute a */
static int attr_run(const ofs_u8 *a, ofs_u32 vcn, struct ofs_ntfs_run *r)
{
    ofs_u32 alen = rd32(a + 4);
    if (!a[8] || alen < 0x40) return OFS_NTFS_EBAD;
    return run_of(a + rd16(a + 0x20), a + alen, rd32(a + 0x10), vcn, r);
}

/* sector s (512 bytes) of the non-resident attribute a -> *lba (NOBUF:
   sparse) */
static int attr_sector(const struct ofs_ntfs *v, const ofs_u8 *a, ofs_u32 s, ofs_lba *lba)
{
    struct ofs_ntfs_run r;
    ofs_u32 vcn = s >> v->cshift;
    int rc = attr_run(a, vcn, &r);
    if (rc) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    if (r.lcn == NONE) { *lba = NOBUF; return OFS_NTFS_OK; }
    *lba = ((ofs_lba)(r.lcn + (vcn - r.vcn)) << v->cshift) + (s & ((1UL << v->cshift) - 1));
    return OFS_NTFS_OK;
}

/* ---- records ---- */

/* the update sequence fixups of a record or index block of size bytes */
static int fixup(ofs_u8 *b, unsigned size)
{
    unsigned ofs = rd16(b + 4), cnt = rd16(b + 6), i;
    if (cnt < 2 || cnt - 1 != size / 512 || ofs + 2 * cnt > 512) return OFS_NTFS_EBAD;
    for (i = 1; i < cnt; ++i) {
        if (rd16(b + i * 512 - 2) != rd16(b + ofs)) return OFS_NTFS_EBAD;
        b[i * 512 - 2] = b[ofs + 2 * i];
        b[i * 512 - 1] = b[ofs + 2 * i + 1];
    }
    return OFS_NTFS_OK;
}

static int mft_sector(struct ofs_ntfs *v, ofs_u32 s, ofs_lba *lba);
static int attr_is(const ofs_u8 *a, ofs_u32 len, ofs_u32 type, ofs_u32 sel, ofs_u32 vcn);
static const ofs_u8 *find_attr(const struct ofs_ntfs *v, const ofs_u8 *b, ofs_u32 type, ofs_u32 sel);
static int name_sel(const ofs_u8 *nm, unsigned len, ofs_u32 sel);
static const ofs_u8 *res_value(const ofs_u8 *a, ofs_u32 *len);

/* record no of $MFT into idx through the runs known so far (for
   mft_sector: no new lookups from here) */
static int mft_raw(struct ofs_ntfs *v, ofs_u32 no)
{
    unsigned n = v->rec_size / 512, i;
    ofs_lba lba;
    int r;
    v->idx_no = NONE;
    for (i = 0; i < n; ++i) {
        if ((r = mft_sector(v, no * n + i, &lba))) return r;
        if (blk_read(v, lba, v->idx + i * 512)) return OFS_NTFS_EIO;
    }
    if (memcmp(v->idx, "FILE", 4) || fixup(v->idx, v->rec_size) || !(rd16(v->idx + 0x16) & 1))
        return OFS_NTFS_EBAD;
    return OFS_NTFS_OK;
}

/* the run of $MFT's data with vcn from its runlist (record 0, or the
   record its attribute list names), into the cache */
static int mft_lookup(struct ofs_ntfs *v, ofs_u32 vcn)
{
    const ofs_u8 *a, *l, *end, *val, *rend;
    ofs_u32 alen, len, target = NONE;
    struct ofs_ntfs_run r;
    int rc, pass;
    for (pass = 0; pass < 2; ++pass) {
        if ((rc = mft_raw(v, pass ? target : 0))) return rc;
        rend = v->idx + v->rec_size;
        for (a = v->idx + rd16(v->idx + 0x14); a + 0x18 <= rend && rd32(a) != AT_END; a += alen) {
            alen = rd32(a + 4);
            if (alen < 0x18 || alen > (ofs_u32)(rend - a)) return OFS_NTFS_EBAD;
            if (attr_is(a, alen, AT_DATA, 0, vcn) && a[8]) {
                if ((rc = attr_run(a, vcn, &r))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
                if (r.lcn == NONE) return OFS_NTFS_EBAD;
                if (v->mft_nruns < OFS_NTFS_MFTRUNS) v->mft[v->mft_nruns++] = r;
                else {
                    v->mft[v->mft_next] = r;    /* the first run stays */
                    if (++v->mft_next == OFS_NTFS_MFTRUNS) v->mft_next = 1;
                }
                return OFS_NTFS_OK;
            }
        }
        /* not in this record: the attribute list of record 0 */
        if (pass || !(l = find_attr(v, v->idx, AT_LIST, 0))) break;
        if (l[8]) {                             /* non-resident: into idx */
            ofs_u8 la[128];
            ofs_u32 i;
            ofs_lba lba;
            if ((alen = rd32(l + 4)) > sizeof(la) || rd32(l + 0x34) || (len = rd32(l + 0x30)) > OFS_NTFS_MAXREC)
                return OFS_NTFS_ESIZE;
            memcpy(la, l, alen);
            for (i = 0; i * 512 < len; ++i) {
                if ((rc = attr_sector(v, la, i, &lba))) return rc;
                if (lba == NOBUF) return OFS_NTFS_EBAD;
                if (blk_read(v, lba, v->idx + i * 512)) return OFS_NTFS_EIO;
            }
            val = v->idx;
        } else if (!(val = res_value(l, &len))) break;
        for (l = val, end = val + len; l + 0x1A <= end && rd16(l + 4) >= 0x1A && l + rd16(l + 4) <= end; l += rd16(l + 4)) {
            if (rd32(l) != AT_DATA || l[6]) continue;
            if (rd32(l + 0x0C) || rd32(l + 8) > vcn) break;
            target = rd32(l + 0x10);
        }
        if (target == NONE || !target) break;
    }
    return OFS_NTFS_EBAD;
}

static int mft_sector(struct ofs_ntfs *v, ofs_u32 s, ofs_lba *lba)
{
    ofs_u32 vcn = s >> v->cshift;
    unsigned i, tries;
    int rc;
    for (tries = 0; tries < 2; ++tries) {
        for (i = 0; i < v->mft_nruns; ++i)
            if (vcn >= v->mft[i].vcn && vcn - v->mft[i].vcn < v->mft[i].len) {
                *lba = ((ofs_lba)(v->mft[i].lcn + (vcn - v->mft[i].vcn)) << v->cshift) + (s & ((1UL << v->cshift) - 1));
                return OFS_NTFS_OK;
            }
        if (tries || v->mft_busy) break;
        v->mft_busy = 1;
        rc = mft_lookup(v, vcn);
        v->mft_busy = 0;
        if (rc) return rc;
    }
    return OFS_NTFS_EBAD;
}

/* MFT record no into b (*cached tells what it holds) */
static int load_rec(struct ofs_ntfs *v, ofs_u32 no, ofs_u8 *b, ofs_u32 *cached)
{
    unsigned n = v->rec_size / 512, i;
    ofs_u32 s = no * n;
    ofs_lba lba;
    int r;
    if (*cached == no) return OFS_NTFS_OK;
    *cached = NONE;
    for (i = 0; i < n; ++i) {
        if ((r = mft_sector(v, s + i, &lba))) return r;
        if (blk_read(v, lba, b + i * 512)) return OFS_NTFS_EIO;
    }
    if (memcmp(b, "FILE", 4) || fixup(b, v->rec_size)) return OFS_NTFS_EBAD;
    if (!(rd16(b + 0x16) & 1)) return OFS_NTFS_END;            /* not in use */
    *cached = no;
    return OFS_NTFS_OK;
}

/* The attribute of type and name (sel: SEL_NONE, SEL_I30, a stream's) in
   record b, or 0. */
static const ofs_u8 *find_attr(const struct ofs_ntfs *v, const ofs_u8 *b, ofs_u32 type, ofs_u32 sel)
{
    const ofs_u8 *a = b + rd16(b + 0x14), *end = b + v->rec_size;
    ofs_u32 t, len;
    while (a + 8 <= end) {
        t = rd32(a);
        if (t == AT_END) break;
        len = rd32(a + 4);
        if (len < 0x18 || len > (ofs_u32)(end - a)) break;
        if (t == type && (ofs_u32)rd16(a + 0x0A) + 2UL * a[9] <= len &&
            name_sel(a + rd16(a + 0x0A), a[9], sel)) return a;
        a += len;
    }
    return 0;
}

/* the value of a resident attribute, *len its length */
static const ofs_u8 *res_value(const ofs_u8 *a, ofs_u32 *len)
{
    ofs_u32 alen = rd32(a + 4), voff = rd16(a + 0x14);
    *len = rd32(a + 0x10);
    if (a[8] || voff > alen || *len > alen - voff) return 0;    /* no wrap */
    return a + rd16(a + 0x14);
}

/* ---- times ---- */

/* NTFS time (100 ns from 1601, UTC) -> DOS date and time */
static void dos_time(const ofs_u8 *p, ofs_s16 tz, ofs_u16 *time, ofs_u16 *date)
{
    ofs_u32 secs, days, y, m, d;
    ofs_u64 t = (ofs_u64)rd32(p + 4) << 32 | rd32(p);
    t /= 10000000UL;                            /* seconds from 1601 */
    if (tz < 0) t -= (ofs_u32)-tz * 60UL; else t += (ofs_u32)tz * 60UL;   /* local time */
    if (t < 11960035200UL) { *time = 0; *date = 1 << 5 | 1; return; }   /* before 1980 */
    t -= 11644473600UL;                         /* from 1970 */
    secs = t > 0xFFFFFFFFUL ? 0xFFFFFFFFUL : (ofs_u32)t;
    days = secs / 86400; secs %= 86400;
    /* civil from days (Howard Hinnant), days from 1970-03-01 */
    days += 719468UL;
    {
        ofs_u32 era = days / 146097, doe = days - era * 146097;
        ofs_u32 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
        ofs_u32 doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
        d = doy - (153 * mp + 2) / 5 + 1;
        m = mp < 10 ? mp + 3 : mp - 9;
        y = yoe + era * 400 + (m <= 2);
    }
    if (y < 1980) { *time = 0; *date = 1 << 5 | 1; return; }
    if (y > 2107) y = 2107;
    *date = (ofs_u16)((y - 1980) << 9 | m << 5 | d);
    *time = (ofs_u16)((secs / 3600) << 11 | (secs / 60 % 60) << 5 | (secs % 60) / 2);
}

/* ---- mounting ---- */

int ofs_ntfs_probe(const ofs_u8 OFS_FAR *boot)
{
    return boot[3] == 'N' && boot[4] == 'T' && boot[5] == 'F' && boot[6] == 'S' &&
           boot[7] == ' ' && boot[510] == 0x55 && boot[511] == 0xAA;
}

/* the size of a record or index block from the boot sector byte c */
static ofs_u32 rec_bytes(ofs_s8 c, unsigned cshift)
{
    if (c < 0) return c < -20 ? 0 : 1UL << -c;
    return (ofs_u32)(ofs_u8)c << (cshift + 9);
}

static int stat_rec(struct ofs_ntfs *, ofs_u32, struct ofs_ntfs_ent *);

int ofs_ntfs_mount(struct ofs_ntfs *v, ofs_ntfs_read_fn read, void *dev, ofs_lba start,
                    unsigned sshift, const struct ofs_cp *cp, ofs_u8 *buf)
{
    const ofs_u8 *b, *a, *val;
    ofs_u32 spc, rs, is, len, vcn, alen;
    struct ofs_ntfs_run r;
    unsigned i;
    int rc;
    memset(v, 0, sizeof(*v));
    v->read = read; v->dev = dev; v->start = start; v->cp = cp;
    v->sshift = (ofs_u8)(sshift ? sshift : 9);
    if (v->sshift < 9 || (1UL << v->sshift) > OFS_NTFS_MAXSECT) return OFS_NTFS_ESIZE;
    v->rec = buf; v->rec2 = buf + OFS_NTFS_MAXREC; v->idx = buf + 2 * OFS_NTFS_MAXREC;
    v->buf = buf + 3 * OFS_NTFS_MAXREC;
    v->buf_lba = NOBUF; v->rec_no = v->rec2_no = v->idx_no = NONE; v->free = NONE;
    if (!(b = sector(v, 0))) return OFS_NTFS_EIO;
    if (!ofs_ntfs_probe(b)) return OFS_NTFS_EBAD;
    if (rd16(b + 0x0B) != 1u << v->sshift) return OFS_NTFS_ESIZE;
    spc = b[0x0D];
    if (spc > 0x80) spc = 1UL << (256 - spc);
    for (i = 0; i < 16 && (1UL << i) != spc; ++i) ;
    if (i == 16) return OFS_NTFS_EBAD;
    v->cshift = (ofs_u8)(i + v->sshift - 9);   /* blocks per cluster */
    rs = rec_bytes((ofs_s8)b[0x40], v->cshift);
    is = rec_bytes((ofs_s8)b[0x44], v->cshift);
    if (rs < 1024 || rs > OFS_NTFS_MAXREC || (rs & 511) || is < 512 || is > OFS_NTFS_MAXREC || (is & 511))
        return OFS_NTFS_ESIZE;
    v->rec_size = (ofs_u16)rs; v->idx_size = (ofs_u16)is;
    v->clusters = (rd32(b + 0x2C) ? NONE : rd32(b + 0x28)) >> i;   /* device sectors */
    v->serial = rd32(b + 0x48);
    /* $MFT's first run from the boot sector, then its own runlist */
    v->mft[0].vcn = 0; v->mft[0].len = (rs + (512UL << v->cshift) - 1) >> (9 + v->cshift);
    v->mft[0].lcn = rd32(b + 0x30);
    if (rd32(b + 0x34)) return OFS_NTFS_ESIZE;
    v->mft_nruns = 1; v->mft_next = 1;
    if ((rc = load_rec(v, 0, v->rec, &v->rec_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    if (!(a = find_attr(v, v->rec, AT_DATA, 0)) || !a[8]) return OFS_NTFS_EBAD;
    alen = rd32(a + 0x18) + 1;                  /* highest VCN + 1 */
    v->mft_nruns = 0;
    for (vcn = 0; vcn < alen && v->mft_nruns < OFS_NTFS_MFTRUNS; vcn = r.vcn + r.len) {
        if ((rc = attr_run(a, vcn, &r)) || r.lcn == NONE) return OFS_NTFS_EBAD;
        v->mft[v->mft_nruns++] = r;
    }
    /* the label and the dirty flag ($Volume) */
    if (load_rec(v, 3, v->rec, &v->rec_no) == OFS_NTFS_OK) {
        if ((a = find_attr(v, v->rec, AT_VNAME, 0)) && (val = res_value(a, &len))) {
            len /= 2;
            if (len > 32) len = 32;
            for (i = 0; i < len; ++i) v->label[i] = rd16(val + 2 * i);
            v->label_len = (ofs_u8)len;
        }
        if ((a = find_attr(v, v->rec, AT_VINFO, 0)) && (val = res_value(a, &len)) && len >= 12)
            v->dirty = (ofs_u8)(rd16(val + 10) & 1);
    }
    return OFS_NTFS_OK;
}

void ofs_ntfs_rootdir(const struct ofs_ntfs *v, struct ofs_ntfs_file *f)
{
    (void)v;
    memset(f, 0, sizeof(*f));
    f->first = OFS_NTFS_ROOT;
    f->root = 1;
}

/* ---- file data ---- */

/* Attribute names: sel SEL_NONE (unnamed), SEL_I30 ("$I30", the
   directory index), or a named data stream's: its length in UTF-16 units
   above SEL_HASH, below the low 24 bits of the FNV-1a hash of its units
   with a-z in capitals (Windows compares stream names without case; only
   ASCII is folded here).  A selector is exact as long as no two streams
   of a file share one: ofs_ntfs_stream refuses a file where they do. */
#define SEL_NONE 0UL
#define SEL_I30  1UL
#define SEL_HASH 24

static ofs_u16 fold(ofs_u16 c) { return c >= 'a' && c <= 'z' ? (ofs_u16)(c - 32) : c; }

/* the selector of a stream name of len units (1-255): from name, or as
   stored (UTF-16LE) at nm when name is 0 */
static ofs_u32 sel_of(const ofs_u16 *name, const ofs_u8 *nm, unsigned len)
{
    ofs_u32 h = 2166136261UL;
    unsigned i;
    ofs_u16 c;
    for (i = 0; i < len; ++i) {
        c = fold(name ? name[i] : rd16(nm + 2 * i));
        h = (h ^ (c & 0xFF)) * 16777619UL;
        h = (h ^ (c >> 8)) * 16777619UL;
    }
    return (ofs_u32)len << SEL_HASH | (h & 0xFFFFFFUL);
}

static ofs_u32 stream_sel(const ofs_u16 *name, unsigned len) { return sel_of(name, 0, len); }

/* does the name of len units at nm (as stored: UTF-16LE) match sel? */
static int name_sel(const ofs_u8 *nm, unsigned len, ofs_u32 sel)
{
    if (sel == SEL_NONE) return !len;
    if (sel == SEL_I30) return len == 4 && !memcmp(nm, "$\0I\0" "3\0" "0\0", 8);
    return len == sel >> SEL_HASH && sel_of(0, nm, len) == sel;
}

/* Does the attribute a of a record match type, name (sel) and, when
   non-resident, cover vcn? */
static int attr_is(const ofs_u8 *a, ofs_u32 len, ofs_u32 type, ofs_u32 sel, ofs_u32 vcn)
{
    if (rd32(a) != type) return 0;
    if ((ofs_u32)rd16(a + 0x0A) + 2UL * a[9] > len || !name_sel(a + rd16(a + 0x0A), a[9], sel)) return 0;
    return !a[8] || (len >= 0x40 && vcn >= rd32(a + 0x10) && vcn <= rd32(a + 0x18));
}

/* the value of the attribute list l: *val, *len (a non-resident one read
   into idx) */
static int list_value(struct ofs_ntfs *v, const ofs_u8 *l, const ofs_u8 **val, ofs_u32 *len)
{
    if (l[8]) {                                 /* non-resident: into idx */
        ofs_u32 i;
        ofs_lba lba;
        int rc;
        if (rd32(l + 0x34) || (*len = rd32(l + 0x30)) > OFS_NTFS_MAXREC) return OFS_NTFS_ESIZE;
        v->idx_no = NONE;
        for (i = 0; i * 512 < *len; ++i) {
            if ((rc = attr_sector(v, l, i, &lba))) return rc;
            if (lba == NOBUF) return OFS_NTFS_EBAD;
            if (blk_read(v, lba, v->idx + i * 512)) return OFS_NTFS_EIO;
        }
        *val = v->idx;
    } else if (!(*val = res_value(l, len))) return OFS_NTFS_EBAD;
    return OFS_NTFS_OK;
}

/* The attribute of type and name (sel) of record no that covers
   vcn (resident ones: any vcn), through the attribute list when the record
   has one (a non-resident list is read into idx): *pa points into b, which
   then holds the record it is in (*cached its number).  END when the
   record has no such attribute. */
static int ext_attr(struct ofs_ntfs *v, ofs_u32 no, ofs_u32 type, ofs_u32 sel, ofs_u32 vcn,
                    ofs_u8 *b, ofs_u32 *cached, const ofs_u8 **pa)
{
    const ofs_u8 *a, *l, *end, *val, *rend;
    ofs_u32 len, target = NONE, alen;
    int rc, any = 0;
    if ((rc = load_rec(v, no, b, cached))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    for (a = b + rd16(b + 0x14), rend = b + v->rec_size; a + 0x18 <= rend && rd32(a) != AT_END; a += alen) {
        alen = rd32(a + 4);
        if (alen < 0x18 || alen > (ofs_u32)(rend - a)) return OFS_NTFS_EBAD;
        if (attr_is(a, alen, type, sel, vcn)) { *pa = a; return OFS_NTFS_OK; }
    }
    if (!(l = find_attr(v, b, AT_LIST, 0))) return OFS_NTFS_END;
    if ((rc = list_value(v, l, &val, &len))) return rc;
    /* the last entry of the type that starts at or before vcn */
    for (l = val, end = val + len; l + 0x1A <= end && rd16(l + 4) >= 0x1A && l + rd16(l + 4) <= end; l += rd16(l + 4)) {
        if (rd32(l) != type) continue;
        if (l + l[7] + 2 * l[6] > end || !name_sel(l + l[7], l[6], sel)) continue;
        any = 1;
        if (rd32(l + 0x0C) || rd32(l + 8) > vcn) break;
        target = rd32(l + 0x10);
    }
    if (target == NONE) return any ? OFS_NTFS_EBAD : OFS_NTFS_END;
    if (target == no) return OFS_NTFS_EBAD;   /* it was not in the record */
    if ((rc = load_rec(v, target, b, cached))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    for (a = b + rd16(b + 0x14); a + 0x18 <= rend && rd32(a) != AT_END; a += alen) {
        alen = rd32(a + 4);
        if (alen < 0x18 || alen > (ofs_u32)(rend - a)) return OFS_NTFS_EBAD;
        if (attr_is(a, alen, type, sel, vcn)) { *pa = a; return OFS_NTFS_OK; }
    }
    return OFS_NTFS_EBAD;
}

/* the $DATA (sel: unnamed, or a stream's) of record no covering vcn, in
   rec2 */
static int data_attr(struct ofs_ntfs *v, ofs_u32 no, ofs_u32 sel, ofs_u32 vcn, const ofs_u8 **pa)
{
    int rc = ext_attr(v, no, AT_DATA, sel, vcn, v->rec2, &v->rec2_no, pa);
    return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
}

/* ---- compressed files (LZNT1) ----
   A compressed $DATA is cut into compression units (CU) of 16 clusters
   (clusters of 4 KB at most).  A unit with all its clusters allocated is
   stored plain, one without any is zeros, else its first clusters hold
   the LZNT1 stream of the unit: chunks of 4096 bytes, each a 16-bit header
   (bits 0-11: its size in bytes - 3, bit 15: compressed; 0: no more
   chunks, the rest is zeros) and its data.  A chunk refers to itself only,
   so one at a time is decompressed, into idx.  idx_dir is then the file's
   record and idx_no the chunk; a file is never a directory, so load_idx
   does not take it for an index block (and every other user of idx sets
   idx_no to NONE). */

#define CU_CLU   16
#define CHUNK    4096

struct cstream {
    struct ofs_ntfs *v;
    const ofs_u32 *lcn;                        /* the unit's clusters */
    ofs_u32 pos, end;                          /* bytes in the stream */
    const ofs_u8 *s;                           /* sector spos of it */
    ofs_u32 spos;
};

/* the next byte of the stream; -1 at its end, -2 read error */
static int cbyte(struct cstream *c)
{
    ofs_u32 sec;
    ofs_lba lba;
    if (c->pos >= c->end) return -1;
    sec = c->pos >> 9;
    if (!c->s || c->spos != sec) {
        lba = ((ofs_lba)c->lcn[sec >> c->v->cshift] << c->v->cshift) + (sec & ((1UL << c->v->cshift) - 1));
        if (!(c->s = sector(c->v, lba))) return -2;
        c->spos = sec;
    }
    return c->s[(unsigned)(c->pos++ & 511)];
}

#define CBYTE(c, b) if (((b) = cbyte(c)) < 0) return (b) == -2 ? OFS_NTFS_EIO : OFS_NTFS_EBAD

/* the chunk with header hdr that ends at cend into out (4096 bytes) */
static int lznt1(struct cstream *c, ofs_u8 *out, unsigned hdr, ofs_u32 cend)
{
    unsigned dst = 0, tag, bit, tok, lg, i, pt, n;
    int b, b2;
    if (!(hdr & 0x8000)) {                      /* stored */
        if ((hdr & 0xFFF) != CHUNK - 1) return OFS_NTFS_EBAD;
        for (; dst < CHUNK; ++dst) { CBYTE(c, b); out[dst] = (ofs_u8)b; }
        return OFS_NTFS_OK;
    }
    while (c->pos < cend && dst < CHUNK) {
        CBYTE(c, b);
        tag = (unsigned)b;
        for (bit = 0; bit < 8 && c->pos < cend && dst < CHUNK; ++bit, tag >>= 1) {
            if (!(tag & 1)) { CBYTE(c, b); out[dst++] = (ofs_u8)b; continue; }
            CBYTE(c, b); CBYTE(c, b2);
            tok = (unsigned)b | (unsigned)b2 << 8;
            if (!dst) return OFS_NTFS_EBAD;
            /* the more is decompressed, the more bits the offset gets */
            for (i = dst - 1, lg = 0; i >= 0x10; i >>= 1) ++lg;
            pt = (tok >> (12 - lg)) + 1;
            n = (tok & (0xFFFu >> lg)) + 3;
            if (pt > dst) return OFS_NTFS_EBAD;
            for (; n && dst < CHUNK; --n, ++dst) out[dst] = out[dst - pt];
        }
    }
    if (dst < CHUNK) memset(out + dst, 0, CHUNK - dst);
    return OFS_NTFS_OK;
}

/* chunk k (the bytes from k * 4096) of the compressed file f into idx */
static int comp_chunk(struct ofs_ntfs *v, struct ofs_ntfs_file *f, ofs_u32 k)
{
    ofs_u32 lcn[CU_CLU], first, vcn, sec;
    unsigned i, nalloc, per_cu = 2u << v->cshift, j;
    struct ofs_ntfs_run r;
    struct cstream c;
    const ofs_u8 *a;
    ofs_lba lba;
    int rc, b, b2;
    unsigned hdr;
    ofs_u32 chunk = k;
    if (v->idx_dir == f->first && v->idx_no == k) return OFS_NTFS_OK;
    first = k / per_cu * CU_CLU;
    for (i = 0; i < CU_CLU; ++i) {
        vcn = first + i;
        if (!f->rlen || vcn < f->idx || vcn - f->idx >= f->rlen) {
            if ((rc = data_attr(v, f->first, f->sname, vcn, &a))) return rc;
            if (!a[8]) return OFS_NTFS_EBAD;
            if ((rc = attr_run(a, vcn, &r))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
            f->idx = r.vcn; f->clu = r.lcn; f->rlen = r.len;
        }
        lcn[i] = f->clu == NONE ? NONE : f->clu + (vcn - f->idx);
    }
    for (nalloc = 0; nalloc < CU_CLU && lcn[nalloc] != NONE; ++nalloc) ;
    for (i = nalloc; i < CU_CLU; ++i) if (lcn[i] != NONE) return OFS_NTFS_EBAD;
    v->idx_no = NONE;
    k %= per_cu;                                /* the chunk in the unit */
    if (nalloc == CU_CLU) {                     /* stored plain */
        for (j = 0; j < CHUNK / 512; ++j) {
            sec = k * (CHUNK / 512) + j;
            lba = ((ofs_lba)lcn[sec >> v->cshift] << v->cshift) + (sec & ((1UL << v->cshift) - 1));
            if (blk_read(v, lba, v->idx + j * 512)) return OFS_NTFS_EIO;
        }
    } else {
        c.v = v; c.lcn = lcn; c.pos = 0; c.end = (ofs_u32)nalloc << (v->cshift + 9); c.s = 0; c.spos = 0;
        for (;;) {
            if (!nalloc || c.pos + 2 > c.end) hdr = 0;
            else { CBYTE(&c, b); CBYTE(&c, b2); hdr = (unsigned)b | (unsigned)b2 << 8; }
            if (!hdr) { memset(v->idx, 0, CHUNK); break; }
            if (c.pos + (hdr & 0xFFF) + 1 > c.end) return OFS_NTFS_EBAD;
            if (!k) {
                if ((rc = lznt1(&c, v->idx, hdr, c.pos + (hdr & 0xFFF) + 1))) return rc;
                break;
            }
            c.pos += (hdr & 0xFFF) + 1;
            --k;
        }
    }
    v->idx_dir = f->first; v->idx_no = chunk;
    return OFS_NTFS_OK;
}

int ofs_ntfs_read(struct ofs_ntfs *v, struct ofs_ntfs_file *f, ofs_fsize off, void OFS_FAR *buf,
                   ofs_u16 len, ofs_u16 *done)
{
    ofs_u8 OFS_FAR *out = (ofs_u8 OFS_FAR *)buf;
    const ofs_u8 *a, *val, *s;
    ofs_u32 vlen, sec, vcn;
    struct ofs_ntfs_run r;
    unsigned in, n;
    ofs_lba lba;
    int rc;
    *done = 0;
    if (f->nofat == 2) return OFS_NTFS_ECOMP;
    if (off >= f->size) return OFS_NTFS_OK;
    if (len > f->size - off) len = (ofs_u16)(f->size - off);
    if (f->nofat == 1) {                            /* resident */
        if ((rc = data_attr(v, f->first, f->sname, 0, &a))) return rc;
        if (!(val = res_value(a, &vlen)) || off + len > vlen) return OFS_NTFS_EBAD;
        fmemcpy(out, val + (unsigned)off, len);
        *done = len;
        return OFS_NTFS_OK;
    }
    while (len) {
        in = (unsigned)off & (f->nofat == 3 ? CHUNK - 1 : 511);
        n = (f->nofat == 3 ? CHUNK : 512) - in;
        if (n > len) n = len;
        if (off >= f->valid) {
            fmemset(out, 0, n);
        } else if (f->nofat == 3) {                 /* compressed */
            if (f->valid - off < n) n = (unsigned)(f->valid - off);
            if ((rc = comp_chunk(v, f, (ofs_u32)(off >> 12)))) return rc;
            fmemcpy(out, v->idx + in, n);
        } else {
            if (f->valid - off < n) n = (unsigned)(f->valid - off);
            sec = (ofs_u32)(off >> 9);
            vcn = sec >> v->cshift;
            if (!f->rlen || vcn < f->idx || vcn - f->idx >= f->rlen) {
                if ((rc = data_attr(v, f->first, f->sname, vcn, &a))) return rc;
                if (!a[8]) return OFS_NTFS_EBAD;
                if ((rc = attr_run(a, vcn, &r))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
                f->idx = r.vcn; f->clu = r.lcn; f->rlen = r.len;
            }
            if (f->clu == NONE) {
                fmemset(out, 0, n);
            } else {
                lba = ((ofs_lba)(f->clu + (vcn - f->idx)) << v->cshift) + (sec & ((1UL << v->cshift) - 1));
                if (!in && n == 512) {
                    if (blk_read(v, lba, out)) return OFS_NTFS_EIO;
                } else {
                    if (!(s = sector(v, lba))) return OFS_NTFS_EIO;
                    fmemcpy(out, s + in, n);
                }
            }
        }
        out += n; off += n; len -= n; *done += n;
    }
    return OFS_NTFS_OK;
}

int ofs_ntfs_bmap(struct ofs_ntfs *v, struct ofs_ntfs_file *f, ofs_fsize off, ofs_lba *lba)
{
    const ofs_u8 *a;
    struct ofs_ntfs_run r;
    ofs_u32 sec, vcn;
    int rc;
    if (f->nofat || f->root) return OFS_NTFS_ENOSPACE;      /* resident, encrypted, compressed */
    if (off >= f->valid || (off & ((1UL << v->sshift) - 1))) return OFS_NTFS_END;
    sec = (ofs_u32)(off >> 9);
    vcn = sec >> v->cshift;
    if (!f->rlen || vcn < f->idx || vcn - f->idx >= f->rlen) {
        if ((rc = data_attr(v, f->first, f->sname, vcn, &a))) return rc;
        if (!a[8]) return OFS_NTFS_ENOSPACE;
        if ((rc = attr_run(a, vcn, &r))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
        f->idx = r.vcn; f->clu = r.lcn; f->rlen = r.len;
    }
    if (f->clu == NONE) return OFS_NTFS_ENOSPACE;            /* a hole */
    *lba = v->start + ((((ofs_lba)(f->clu + (vcn - f->idx)) << v->cshift) + (sec & ((1UL << v->cshift) - 1))) >>
                       (v->sshift - 9));
    return OFS_NTFS_OK;
}

static int data_stat(struct ofs_ntfs *v, struct ofs_ntfs_file *f);

/* attributes, time and size of record no into e (rec2) */
static int stat_rec(struct ofs_ntfs *v, ofs_u32 no, struct ofs_ntfs_ent *e)
{
    const ofs_u8 *a, *val;
    ofs_u32 len;
    int rc;
    struct ofs_ntfs_file *f = &e->file;
    memset(f, 0, sizeof(*f));
    f->first = no;
    if ((rc = load_rec(v, no, v->rec2, &v->rec2_no))) return rc;
    e->attr = 0; e->time = e->ctime = e->atime = 0; e->date = e->cdate = e->adate = 1 << 5 | 1;
    e->ctime_cs = 0;
    if ((a = find_attr(v, v->rec2, AT_STD, 0)) && (val = res_value(a, &len)) && len >= 36) {
        dos_time(val + 8, v->tz, &e->time, &e->date);
        dos_time(val, v->tz, &e->ctime, &e->cdate);
        dos_time(val + 24, v->tz, &e->atime, &e->adate);
        /* past the 2 s of the DOS form (whole seconds from 1601 and the
           time zone's minutes are even) */
        e->ctime_cs = (ofs_u8)(((ofs_u64)rd32(val + 4) << 32 | rd32(val)) / 100000UL % 200);
        e->attr = (ofs_u16)(rd32(val + 32) & (OFS_NTFS_RDONLY | OFS_NTFS_HIDDEN | OFS_NTFS_SYSTEM | OFS_NTFS_ARCH));
    }
    if (rd16(v->rec2 + 0x16) & 2) {             /* a directory */
        e->attr |= OFS_NTFS_DIR;
        f->root = 1;
        return OFS_NTFS_OK;
    }
    return data_stat(v, f);
}

/* the size and kind of f's data (f->first, f->sname set) */
static int data_stat(struct ofs_ntfs *v, struct ofs_ntfs_file *f)
{
    const ofs_u8 *a;
    ofs_u32 len, fl;
    int rc;
    if ((rc = data_attr(v, f->first, f->sname, 0, &a))) return rc;
    if (!a[8]) {
        if (!res_value(a, &len)) return OFS_NTFS_EBAD;
        f->size = f->valid = len;
        f->nofat = 1;
        return OFS_NTFS_OK;
    }
    fl = rd16(a + 0x0C);
    /* encrypted, or compressed other than LZNT1 in units of 16 clusters
       of 4 KB at most: not read */
    if (fl & 0x4000 || (fl & 0xFF && ((fl & 0xFF) != 1 || a[0x22] != 4 || v->cshift > 3))) f->nofat = 2;
    else if (fl & 0xFF) f->nofat = 3;           /* compressed (LZNT1) */
    /* the size within the allocated size (holes of sparse files count) */
    if (rd32(a + 0x34) > rd32(a + 0x2C) || (rd32(a + 0x34) == rd32(a + 0x2C) && rd32(a + 0x30) > rd32(a + 0x28)))
        return OFS_NTFS_EBAD;
#if defined(__WATCOMC__) || defined(OFS_NARROW)
    if (rd32(a + 0x34)) { f->big = 1; f->size = 0xFFFFFFFFUL; }
    else f->size = rd32(a + 0x30);
    f->valid = rd32(a + 0x3C) ? 0xFFFFFFFFUL : rd32(a + 0x38);
#else
    f->size = (ofs_fsize)rd32(a + 0x34) << 32 | rd32(a + 0x30);
    f->valid = (ofs_fsize)rd32(a + 0x3C) << 32 | rd32(a + 0x38);
#endif
    if (f->valid > f->size) f->valid = f->size;
    return OFS_NTFS_OK;
}

/* ---- named data streams ----
   A file's (or directory's) named $DATA attributes, as Windows keeps
   alternate data streams: listed from the base record, or from the
   attribute list when the record has one (the extent at VCN 0 of each).
   A stream is opened as an ofs_ntfs_file of its own (sname its selector),
   which ofs_ntfs_read, _write and _resize take as they take a file. */

/* the k-th stream of record no: its name (len units) */
static int stream_at(struct ofs_ntfs *v, ofs_u32 no, ofs_u32 k, ofs_u16 *name, unsigned *len)
{
    const ofs_u8 *a, *l, *val, *end, *rend, *nm = 0;
    ofs_u32 alen, vlen;
    unsigned nl = 0, i;
    int rc;
    if ((rc = load_rec(v, no, v->rec2, &v->rec2_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    if ((l = find_attr(v, v->rec2, AT_LIST, SEL_NONE))) {
        if ((rc = list_value(v, l, &val, &vlen))) return rc;
        for (l = val, end = val + vlen; l + 0x1A <= end && rd16(l + 4) >= 0x1A && l + rd16(l + 4) <= end;
             l += rd16(l + 4)) {
            if (rd32(l) != AT_DATA || !l[6] || rd32(l + 8) || rd32(l + 0x0C)) continue;
            if (l + l[7] + 2 * l[6] > end) return OFS_NTFS_EBAD;
            if (k--) continue;
            nm = l + l[7]; nl = l[6];
            break;
        }
    } else {
        for (a = v->rec2 + rd16(v->rec2 + 0x14), rend = v->rec2 + v->rec_size;
             a + 0x18 <= rend && rd32(a) != AT_END; a += alen) {
            alen = rd32(a + 4);
            if (alen < 0x18 || alen > (ofs_u32)(rend - a)) return OFS_NTFS_EBAD;
            if (rd32(a) != AT_DATA || !a[9]) continue;
            if ((ofs_u32)rd16(a + 0x0A) + 2UL * a[9] > alen) return OFS_NTFS_EBAD;
            if (a[8] && (alen < 0x40 || rd32(a + 0x10) || rd32(a + 0x14))) continue;
            if (k--) continue;
            nm = a + rd16(a + 0x0A); nl = a[9];
            break;
        }
    }
    if (!nm) return OFS_NTFS_END;
    for (i = 0; i < nl; ++i) name[i] = rd16(nm + 2 * i);
    *len = nl;
    return OFS_NTFS_OK;
}

int ofs_ntfs_stream_next(struct ofs_ntfs *v, struct ofs_ntfs_file *f, ofs_u32 *pos, ofs_u16 *name, unsigned *len)
{
    int rc = stream_at(v, f->first, *pos, name, len);
    if (!rc) ++*pos;
    return rc;
}

static int same_name(const ofs_u16 *a, const ofs_u16 *b, unsigned len)
{
    unsigned i;
    for (i = 0; i < len; ++i)
        if (fold(a[i]) != fold(b[i])) return 0;
    return 1;
}

int ofs_ntfs_stream(struct ofs_ntfs *v, struct ofs_ntfs_file *f, const ofs_u16 *name, unsigned len,
                    struct ofs_ntfs_file *out)
{
    ofs_u16 u[255];
    unsigned ul;
    ofs_u32 k, sel;
    int rc, found = 0;
    if (!len || len > 255) return OFS_NTFS_ENAME;
    sel = stream_sel(name, len);
    for (k = 0; (rc = stream_at(v, f->first, k, u, &ul)) == OFS_NTFS_OK; ++k) {
        if (stream_sel(u, ul) != sel) continue;
        if (ul != len || !same_name(u, name, len)) return OFS_NTFS_ENOSPACE;   /* two share a selector */
        found = 1;
    }
    if (rc != OFS_NTFS_END) return rc;
    if (!found) return OFS_NTFS_ENOATTR;
    memset(out, 0, sizeof(*out));
    out->first = f->first;
    out->sname = sel;
    return data_stat(v, out);
}

/* ---- directories ---- */

#define IT_STAT 1                               /* attributes, size, time */
#define IT_DOS  2                               /* DOS-only names too */
#define UNUSED  2                               /* load_idx: a free index block */

/* the index block k of directory dir into v->idx; END past the last,
   1 when the block is not in use */
static int load_idx(struct ofs_ntfs *v, ofs_u32 dir, ofs_u32 k)
{
    const ofs_u8 *a, *bm, *val;
    ofs_u32 len, s, n = v->idx_size / 512, i, blocks, vcn;
    ofs_lba lba, lbas[OFS_NTFS_MAXREC / 512];
    int rc;
    if (v->idx_dir == dir && v->idx_no == k) return OFS_NTFS_OK;
    rc = ext_attr(v, dir, AT_IALLOC, 1, 0, v->rec, &v->rec_no, &a);
    if (rc == OFS_NTFS_END) return OFS_NTFS_END;
    if (rc) return rc;
    if (!a[8]) return OFS_NTFS_END;
    blocks = rd32(a + 0x34) ? NONE : rd32(a + 0x30) / v->idx_size;
    if (k >= blocks) return OFS_NTFS_END;
    rc = ext_attr(v, dir, AT_BITMAP, 1, (k / 4096) >> v->cshift, v->rec, &v->rec_no, &bm);
    if (!rc) {
        if (!bm[8]) {
            if (!(val = res_value(bm, &len))) return OFS_NTFS_EBAD;
            if (k / 8 < len && !(val[k / 8] >> (k & 7) & 1)) return UNUSED;
        } else {
            if ((rc = attr_sector(v, bm, k / 4096, &lba))) return rc;
            if (lba == NOBUF) return UNUSED;
            if (!(val = sector(v, lba))) return OFS_NTFS_EIO;
            if (!(val[k / 8 % 512] >> (k & 7) & 1)) return UNUSED;
        }
    } else if (rc != OFS_NTFS_END) return rc;
    if ((rc = ext_attr(v, dir, AT_IALLOC, 1, (k * n) >> v->cshift, v->rec, &v->rec_no, &a)))
        return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    /* the sectors of the block first (finding another extent may read a
       non-resident attribute list into idx), then the block */
    s = k * n;
    for (i = 0; i < n; ++i) {
        vcn = (s + i) >> v->cshift;
        if (!a[8] || vcn < rd32(a + 0x10) || vcn > rd32(a + 0x18))
            if ((rc = ext_attr(v, dir, AT_IALLOC, 1, vcn, v->rec, &v->rec_no, &a)))
                return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
        if ((rc = attr_sector(v, a, s + i, &lbas[i]))) return rc;
        if (lbas[i] == NOBUF) return OFS_NTFS_EBAD;
    }
    v->idx_no = NONE;
    for (i = 0; i < n; ++i) {
        if (blk_read(v, lbas[i], v->idx + i * 512)) return OFS_NTFS_EIO;
        v->idx_lba[i] = lbas[i];
    }
    if (memcmp(v->idx, "INDX", 4) || fixup(v->idx, v->idx_size)) return OFS_NTFS_EBAD;
    v->idx_dir = dir; v->idx_no = k;
    return OFS_NTFS_OK;
}

static int iterate(struct ofs_ntfs *v, struct ofs_ntfs_file *dir, ofs_u32 *pos, struct ofs_ntfs_ent *e, unsigned how)
{
    const ofs_u8 *a, *base, *p, *key, *val;
    ofs_u32 blk, off, first, used, len, no;
    unsigned elen, klen, i;
    int rc;
    for (;;) {
        blk = *pos >> 16; off = *pos & 0xFFFF;
        if (!blk) {
            if ((rc = ext_attr(v, dir->first, AT_IROOT, 1, 0, v->rec, &v->rec_no, &a)))
                return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
            if (!(val = res_value(a, &len)) || len < 32) return OFS_NTFS_EBAD;
            base = val + 16;
            if (rd32(base + 4) > len - 16) return OFS_NTFS_EBAD;
        } else {
            rc = load_idx(v, dir->first, blk - 1);
            if (rc == UNUSED) { *pos = (blk + 1) << 16; continue; }
            if (rc) return rc;
            base = v->idx + 24;
            if (rd32(base + 4) > (ofs_u32)v->idx_size - 24) return OFS_NTFS_EBAD;
        }
        first = rd32(base); used = rd32(base + 4);
        if (!off) off = first;
        if (off < first || off + 16 > used) return OFS_NTFS_EBAD;
        p = base + off;
        elen = rd16(p + 8); klen = rd16(p + 10);
        if (elen < 16 || off + elen > used || 16 + klen > elen) return OFS_NTFS_EBAD;
        if (rd16(p + 12) & 2) {                 /* the last entry of this node */
            *pos = (blk + 1) << 16;
            continue;
        }
        e->pos = blk << 16 | off;
        *pos = blk << 16 | (off + elen);
        no = rd32(p);
        key = p + 16;
        if (klen < 66 || 66u + 2u * key[64] > klen) return OFS_NTFS_EBAD;
        if (no < 16 || rd16(p + 4)) continue;   /* system files */
        e->ns = key[65];
        if (e->ns == 2 && !(how & IT_DOS)) continue;
        e->name_len = key[64];
        for (i = 0; i < e->name_len; ++i) e->name[i] = rd16(key + 66 + 2 * i);
        if (how & IT_STAT) {
            rc = stat_rec(v, no, e);
            if (rc == OFS_NTFS_END) continue;  /* a stale entry */
            if (rc) return rc;
        } else {
            memset(&e->file, 0, sizeof(e->file));
            e->file.first = no;
            e->attr = (rd32(key + 56) & F_DIR) ? OFS_NTFS_DIR : 0;
        }
        return OFS_NTFS_OK;
    }
}

int ofs_ntfs_dir_next(struct ofs_ntfs *v, struct ofs_ntfs_file *dir, ofs_u32 *pos, struct ofs_ntfs_ent *e)
{
    int rc = iterate(v, dir, pos, e, IT_STAT);
    return rc;
}

int ofs_ntfs_dir_name(struct ofs_ntfs *v, struct ofs_ntfs_file *dir, ofs_u32 *pos, struct ofs_ntfs_ent *e)
{
    return iterate(v, dir, pos, e, 0);
}

int ofs_ntfs_stat(struct ofs_ntfs *v, struct ofs_ntfs_ent *e)
{
    int rc = stat_rec(v, e->file.first, e);
    return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
}

/* ---- 8.3 names ---- */

/* Calls fn for each $FILE_NAME of record no (also those in other records
   of its attribute list) until it returns 1; the value is in rec2. */
typedef int (*fname_fn)(struct ofs_ntfs *, const ofs_u8 *val, ofs_u32 len, void *ctx);

static int fnames_in(struct ofs_ntfs *v, fname_fn fn, void *ctx)
{
    const ofs_u8 *a = v->rec2 + rd16(v->rec2 + 0x14), *end = v->rec2 + v->rec_size, *val;
    ofs_u32 alen, len;
    for (; a + 0x18 <= end && rd32(a) != AT_END; a += alen) {
        alen = rd32(a + 4);
        if (alen < 0x18 || alen > (ofs_u32)(end - a)) return OFS_NTFS_EBAD;
        if (rd32(a) == AT_FNAME && (val = res_value(a, &len)) && len >= 0x42 &&
            0x42u + 2u * val[0x40] <= len && fn(v, val, len, ctx)) return 1;
    }
    return 0;
}

#define FN_EXT 8                                /* records of a list looked at */

static int each_fname(struct ofs_ntfs *v, ofs_u32 no, fname_fn fn, void *ctx)
{
    const ofs_u8 *l, *val, *end;
    ofs_u32 len, ext[FN_EXT], t;
    unsigned n = 0, i;
    int rc;
    if ((rc = load_rec(v, no, v->rec2, &v->rec2_no))) return rc;
    if ((rc = fnames_in(v, fn, ctx))) return rc;
    if (!(l = find_attr(v, v->rec2, AT_LIST, 0))) return 0;
    if (l[8]) {                                 /* non-resident: into idx */
        ofs_lba lba;
        if (rd32(l + 0x34) || (len = rd32(l + 0x30)) > OFS_NTFS_MAXREC) return OFS_NTFS_ESIZE;
        v->idx_no = NONE;
        for (i = 0; i * 512 < len; ++i) {
            if ((rc = attr_sector(v, l, i, &lba))) return rc;
            if (lba == NOBUF) return OFS_NTFS_EBAD;
            if (blk_read(v, lba, v->idx + i * 512)) return OFS_NTFS_EIO;
        }
        val = v->idx;
    } else if (!(val = res_value(l, &len))) return OFS_NTFS_EBAD;
    for (l = val, end = val + len; l + 0x1A <= end && rd16(l + 4) >= 0x1A && l + rd16(l + 4) <= end; l += rd16(l + 4)) {
        if (rd32(l) != AT_FNAME || (t = rd32(l + 0x10)) == no) continue;
        for (i = 0; i < n && ext[i] != t; ++i) ;
        if (i == n && n < FN_EXT) ext[n++] = t;
    }
    for (i = 0; i < n; ++i) {
        if ((rc = load_rec(v, ext[i], v->rec2, &v->rec2_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
        if ((rc = fnames_in(v, fn, ctx))) return rc;
    }
    return 0;
}

/* the 8.3 name of a long name without a DOS name: as much of its basis as
   fits before "~" and the record number in base 36 (unique, and the
   record number leads ofs_ntfs_lookup straight to the file) */
static void gen_name(char fcb[11], ofs_u32 no)
{
    char tail[8];
    unsigned t = sizeof(tail), len, keep;
    do { tail[--t] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"[no % 36]; no /= 36; } while (no && t > 1);
    tail[--t] = '~';
    for (len = 8; len && fcb[len-1] == ' '; --len) ;
    keep = 8 - (sizeof(tail) - t);
    if (len > keep) len = keep;
    memcpy(fcb + len, tail + t, sizeof(tail) - t);
    for (len += sizeof(tail) - t; len < 8; ++len) fcb[len] = ' ';
}

struct twin { ofs_u32 dir; char *fcb; };

/* a DOS name (name space 2) of the file in the directory */
static int find_twin(struct ofs_ntfs *v, const ofs_u8 *val, ofs_u32 len, void *ctx)
{
    struct twin *t = (struct twin *)ctx;
    ofs_u16 name[12];
    unsigned i, n = val[0x40];
    (void)len;
    if (val[0x41] != 2 || rd32(val) != t->dir || rd16(val + 4) || n > 12) return 0;
    for (i = 0; i < n; ++i) name[i] = rd16(val + 0x42 + 2 * i);
    ofs_cp_basis(v->cp, name, n, t->fcb);
    return 1;
}

int ofs_ntfs_short(struct ofs_ntfs *v, struct ofs_ntfs_file *d, const struct ofs_ntfs_ent *ent, char fcb[11])
{
    struct twin t;
    int rc;
    if (!ofs_cp_basis(v->cp, ent->name, ent->name_len, fcb)) return OFS_NTFS_OK;
    t.dir = d->first; t.fcb = fcb;              /* the 8.3 twin Windows made */
    if ((rc = each_fname(v, ent->file.first, find_twin, &t)) == 1) return OFS_NTFS_OK;
    if (rc && rc != OFS_NTFS_END) return rc;
    gen_name(fcb, ent->file.first);
    return OFS_NTFS_OK;
}

struct gen { ofs_u32 dir, no; const char *fcb; struct ofs_ntfs_ent *ent; int twin, found; };

/* a long name of the file in the directory whose made 8.3 name is fcb
   (into ent); a DOS name there means the file has no made name */
static int find_gen(struct ofs_ntfs *v, const ofs_u8 *val, ofs_u32 len, void *ctx)
{
    struct gen *g = (struct gen *)ctx;
    ofs_u16 name[255];
    char fcb[11];
    unsigned i, n = val[0x40];
    (void)len;
    if (rd32(val) != g->dir || rd16(val + 4)) return 0;
    if (val[0x41] == 2) { g->twin = 1; return 1; }
    for (i = 0; i < n; ++i) name[i] = rd16(val + 0x42 + 2 * i);
    if (g->found || !ofs_cp_basis(v->cp, name, n, fcb)) return 0;
    gen_name(fcb, g->no);
    if (memcmp(fcb, g->fcb, 11)) return 0;
    g->found = 1;
    g->ent->name_len = (ofs_u8)n;
    g->ent->ns = val[0x41];
    memcpy(g->ent->name, name, n * sizeof(name[0]));
    g->ent->file.first = g->no;
    return 0;
}

/* a long name of the file in the directory (for a DOS name found) */
static int find_long(struct ofs_ntfs *v, const ofs_u8 *val, ofs_u32 len, void *ctx)
{
    struct gen *g = (struct gen *)ctx;
    unsigned i;
    (void)v; (void)len;
    if (rd32(val) != g->dir || rd16(val + 4) || val[0x41] == 2) return 0;
    g->ent->name_len = val[0x40];
    g->ent->ns = val[0x41];
    for (i = 0; i < g->ent->name_len; ++i) g->ent->name[i] = rd16(val + 0x42 + 2 * i);
    return 1;
}

/* the record number of a made 8.3 name ("~" and base 36), or NONE */
static ofs_u32 gen_no(const char fcb[11])
{
    ofs_u32 no = 0;
    unsigned i = 8, digits = 0;
    while (i && fcb[i-1] == ' ') --i;
    while (i && fcb[i-1] != '~') {
        --i;
        if (!(fcb[i] >= '0' && fcb[i] <= '9') && !(fcb[i] >= 'A' && fcb[i] <= 'Z')) return NONE;
        ++digits;
    }
    if (!i || !digits || digits > 6) return NONE;
    for (; i < 8 && fcb[i] != ' '; ++i)
        no = no * 36 + (ofs_u32)(fcb[i] <= '9' ? fcb[i] - '0' : fcb[i] - 'A' + 10);
    return no;
}

int ofs_ntfs_lookup(struct ofs_ntfs *v, struct ofs_ntfs_file *d, const char fcb[11], struct ofs_ntfs_ent *ent)
{
    char name[11];
    ofs_u32 pos = 0, no;
    struct gen g;
    int r;
    g.dir = d->first; g.fcb = fcb; g.ent = ent; g.twin = g.found = 0;
    /* a made name: its record, no search */
    if ((no = gen_no(fcb)) != NONE && no >= 16) {
        g.no = no;
        r = each_fname(v, no, find_gen, &g);
        if (r == OFS_NTFS_EIO) return r;
        if (r == 0 && g.found) goto found;
        /* else a real 8.3 name with "~", or no such record */
        g.found = g.twin = 0;
    }
    /* else the 8.3 names as they are, and the DOS names Windows made */
    for (;;) {
        r = iterate(v, d, &pos, ent, IT_DOS);
        if (r) return r;
        if (ofs_cp_basis(v->cp, ent->name, ent->name_len, name) || memcmp(name, fcb, 11)) continue;
        if (ent->ns == 2) {                     /* its long name */
            g.no = ent->file.first;
            if ((r = each_fname(v, g.no, find_long, &g)) < 0) return r == OFS_NTFS_END ? OFS_NTFS_EBAD : r;
            if (!r) return OFS_NTFS_EBAD;
            ent->file.first = g.no;
        }
        break;
    }
found:
    no = ent->file.first;
    r = stat_rec(v, no, ent);
    ent->pos = 0;
    return r == OFS_NTFS_END ? OFS_NTFS_EBAD : r;
}

int ofs_ntfs_free(struct ofs_ntfs *v, ofs_u32 *free_clusters)
{
    const ofs_u8 *a, *s;
    ofs_u32 c = 0, sec, nsec = (v->clusters + 4095) / 4096, bit, left;
    ofs_lba lba;
    unsigned i, b;
    int rc;
    if (v->free != NONE) { *free_clusters = v->free; return OFS_NTFS_OK; }
    if ((rc = load_rec(v, 6, v->rec2, &v->rec2_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    if (!(a = find_attr(v, v->rec2, AT_DATA, 0)) || !a[8]) return OFS_NTFS_EBAD;
    for (sec = 0; sec < nsec; ++sec) {
        if ((rc = attr_sector(v, a, sec, &lba))) return rc;
        left = v->clusters - sec * 4096;
        if (lba == NOBUF) { c += left > 4096 ? 4096 : left; continue; }
        if (!(s = sector(v, lba))) return OFS_NTFS_EIO;
        for (i = 0; i < 512 && left; ++i)
            for (b = 0, bit = s[i]; b < 8 && left; ++b, --left)
                if (!(bit >> b & 1)) ++c;
    }
    v->free = c;
    *free_clusters = c;
    return OFS_NTFS_OK;
}

/* ---- extended attributes ----
   As Windows NT keeps them (ntfs-3g's and Linux ntfs3's description of
   the layout; own code): $EA_INFORMATION (resident, 8 bytes: the packed
   size -- 4 + name + NUL + value per EA, as OS/2's FEA --, the count of
   EAs flagged "need" (80h), the unpacked size, i.e. $EA's) and $EA, the
   EAs one after the other: the offset to the next (also in the last, 0
   read as "the rest"), flags, name length, value length (word), the name,
   a NUL, the value, each on a multiple of 4.  The unpacked size is
   repeated in the $FILE_NAMEs and the index entries (offset 3Ch, not for
   a reparse point: as ntfs-3g and ntfs3 write it, though ntfs-3g's
   layout.h calls the field packed_ea_size). */
static ofs_u8 eab[512];            /* a block of a non-resident $EA */
static const ofs_u8 *ea_a;         /* the $EA attribute, in rec2 */
static ofs_u32 ea_len;             /* its value's length */
static ofs_u8 eah[8 + 256];        /* an EA's header and name */

/* the $EA of record no (in rec2): ea_a, ea_len; ea_len 0: none */
static int ea_open(struct ofs_ntfs *v, ofs_u32 no)
{
    int rc = ext_attr(v, no, AT_EA, 0, 0, v->rec2, &v->rec2_no, &ea_a);
    ea_len = 0;
    if (rc) return rc == OFS_NTFS_END ? OFS_NTFS_OK : rc;
    if (!ea_a[8]) return res_value(ea_a, &ea_len) ? OFS_NTFS_OK : OFS_NTFS_EBAD;
    if (rd32(ea_a + 0x34) || rd32(ea_a + 0x30) > 0x40000UL) return OFS_NTFS_EBAD;
    ea_len = rd32(ea_a + 0x30);
    /* in one extent (the attribute list's further ones: not yet) */
    if (rd32(ea_a + 0x10) || (ea_len && rd32(ea_a + 0x18) < (ea_len - 1) / (512UL << v->cshift)))
        return OFS_NTFS_ENOSPACE;
    return OFS_NTFS_OK;
}

/* n bytes of $EA's value at off */
static int ea_get(struct ofs_ntfs *v, ofs_u32 off, void OFS_FAR *dst, ofs_u32 n)
{
    ofs_u8 OFS_FAR *d = (ofs_u8 OFS_FAR *)dst;
    ofs_u32 in, k;
    ofs_lba lba;
    int rc;
    if (off > ea_len || n > ea_len - off) return OFS_NTFS_EBAD;
    if (!ea_a[8]) {
        fmemcpy(d, ea_a + rd16(ea_a + 0x14) + off, n);
        return OFS_NTFS_OK;
    }
    while (n) {
        in = off & 511;
        k = 512 - in < n ? 512 - in : n;
        if ((rc = attr_sector(v, ea_a, off >> 9, &lba))) return rc;
        if (lba == NOBUF) memset(eab, 0, sizeof(eab));
        else if ((rc = blk_read(v, lba, eab))) return rc;
        fmemcpy(d, eab + in, k);
        d += k; off += k; n -= k;
    }
    return OFS_NTFS_OK;
}

/* the EA at *off: its header and name in eah (NUL-terminated), *off past
   it, *at where it began */
static int ea_next(struct ofs_ntfs *v, ofs_u32 *off, ofs_u32 *at)
{
    ofs_u32 need, next;
    int rc;
    if (*off + 8 > ea_len) return OFS_NTFS_EBAD;
    if ((rc = ea_get(v, *off, eah, 8))) return rc;
    need = 8UL + eah[5] + 1 + rd16(eah + 6);
    next = rd32(eah);
    if (!next) next = (need + 3) & ~3UL;
    if (next < need || *off + need > ea_len) return OFS_NTFS_EBAD;
    if ((rc = ea_get(v, *off + 8, eah + 8, eah[5] + 1UL))) return rc;
    if (eah[8 + eah[5]]) return OFS_NTFS_EBAD;
    *at = *off;
    *off = *off + next > ea_len ? ea_len : *off + next;
    return OFS_NTFS_OK;
}

static int ea_same(const char *a, const ofs_u8 *x, unsigned n)
{
    unsigned i;
    for (i = 0; i < n; ++i) {
        unsigned c = (ofs_u8)a[i], d = x[i];
        if (c >= 'a' && c <= 'z') c -= 32;
        if (d >= 'a' && d <= 'z') d -= 32;
        if (c != d) return 0;
    }
    return !a[n];
}

int ofs_ntfs_ea_get(struct ofs_ntfs *v, struct ofs_ntfs_file *f, const char *name, void OFS_FAR *buf,
                    ofs_u16 size, ofs_u16 *len)
{
    ofs_u32 off = 0, at;
    int rc;
    *len = 0;
    if ((rc = ea_open(v, f->first))) return rc;
    while (off < ea_len) {
        if ((rc = ea_next(v, &off, &at))) return rc;
        if (!ea_same(name, eah + 8, eah[5])) continue;
        *len = rd16(eah + 6);
        if (!size) return OFS_NTFS_OK;
        if (*len > size) return OFS_NTFS_ERANGE;
        return ea_get(v, at + 9 + eah[5], buf, *len);
    }
    return OFS_NTFS_ENOATTR;
}

int ofs_ntfs_ea_list(struct ofs_ntfs *v, struct ofs_ntfs_file *f, char OFS_FAR *buf, ofs_u16 size, ofs_u16 *len)
{
    ofs_u32 off = 0, at, total = 0;
    unsigned i;
    int rc;
    *len = 0;
    if ((rc = ea_open(v, f->first))) return rc;
    while (off < ea_len) {
        if ((rc = ea_next(v, &off, &at))) return rc;
        if (size) {
            if (total + eah[5] + 1 > size) return OFS_NTFS_ERANGE;
            for (i = 0; i <= eah[5]; ++i) buf[total + i] = (char)eah[8 + i];
        }
        total += eah[5] + 1UL;
        if (total > 0xFFFFUL) return OFS_NTFS_ERANGE;
    }
    *len = (ofs_u16)total;
    return OFS_NTFS_OK;
}

#ifndef OFS_READONLY
/* ---- writing, stage 1: overwriting in place ----
   Data that has its clusters (or its place in the MFT record) is written
   where it is; nothing is allocated, no size changes, so the volume's
   metadata stays as it was but for the file's $STANDARD_INFORMATION
   (its times and the archive bit) and a resident value.  Those MFT
   records are written with a new update sequence number.  $LogFile is
   not written: the volume is only written when Windows left it clean
   (ofs_ntfs_set_write), so it has nothing to replay over our changes. */

static void wr16(ofs_u8 *p, ofs_u16 x) { p[0] = (ofs_u8)x; p[1] = (ofs_u8)(x >> 8); }
static void wr32(ofs_u8 *p, ofs_u32 x) { wr16(p, (ofs_u16)x); wr16(p + 2, (ofs_u16)(x >> 16)); }
static ofs_u64 rd64(const ofs_u8 *p);
static int runs_get(const ofs_u8 *a, struct ofs_ntfs_run *rs, unsigned *n);

/* the device sector in buf back to the device */
static int buf_flush(struct ofs_ntfs *v)
{
    if (v->write(v->dev, v->start + v->buf_lba, v->buf)) { v->buf_lba = NOBUF; return OFS_NTFS_EWRITE; }
    return OFS_NTFS_OK;
}

/* n bytes from src at offset in of block lba */
static int blk_patch(struct ofs_ntfs *v, ofs_lba lba, unsigned in, const ofs_u8 OFS_FAR *src, unsigned n)
{
    ofs_u8 *s;
    if (v->sshift == 9 && !in && n == 512) {    /* a whole sector */
        if (v->buf_lba == lba) v->buf_lba = NOBUF;
        return v->write(v->dev, v->start + lba, src) ? OFS_NTFS_EWRITE : OFS_NTFS_OK;
    }
    if (!(s = (ofs_u8 *)sector(v, lba))) return OFS_NTFS_EIO;
    fmemcpy(s + in, src, n);
    return buf_flush(v);
}

/* the update sequence of a record or index block of size bytes in memory
   (as fixup left it) for writing: the next number at the end of each
   block, their words into the array; usa_open undoes it */
static int usa_seal(ofs_u8 *b, unsigned size)
{
    unsigned ofs = rd16(b + 4), cnt = rd16(b + 6), i;
    ofs_u16 usn = (ofs_u16)(rd16(b + ofs) + 1);
    if (cnt != size / 512 + 1 || ofs + 2 * cnt > 512) return OFS_NTFS_EBAD;
    if (!usn || usn == 0xFFFF) usn = 1;
    wr16(b + ofs, usn);
    for (i = 1; i < cnt; ++i) {
        b[ofs + 2 * i] = b[i * 512 - 2];
        b[ofs + 2 * i + 1] = b[i * 512 - 1];
        wr16(b + i * 512 - 2, usn);
    }
    return OFS_NTFS_OK;
}

static void usa_open(ofs_u8 *b)
{
    unsigned ofs = rd16(b + 4), cnt = rd16(b + 6), i;
    for (i = 1; i < cnt; ++i) {
        b[i * 512 - 2] = b[ofs + 2 * i];
        b[i * 512 - 1] = b[ofs + 2 * i + 1];
    }
}

/* MFT record no from b (as load_rec left it, fixups undone), with the
   next update sequence number; b stays as it was */
static int write_rec(struct ofs_ntfs *v, ofs_u32 no, ofs_u8 *b)
{
    unsigned n = v->rec_size / 512, i;
    ofs_lba lba;
    int rc;
    /* the other cache must not keep the record as it was */
    if (b != v->rec && v->rec_no == no) v->rec_no = NONE;
    if (b != v->rec2 && v->rec2_no == no) v->rec2_no = NONE;
    if ((rc = usa_seal(b, v->rec_size))) return rc;
    for (i = 0; i < n && !rc; ++i)
        if (!(rc = mft_sector(v, no * n + i, &lba))) rc = blk_patch(v, lba, 0, b + i * 512, 512);
    for (i = 0; i < n && !rc && no < v->mirr_n; ++i)   /* $MFTMirr's copy */
        rc = blk_patch(v, ((ofs_lba)v->mirr_lcn << v->cshift) + (ofs_lba)no * n + i, 0, b + i * 512, 512);
    usa_open(b);
    return rc;
}

/* the index block in idx (load_idx) back where it came from */
static int write_idx(struct ofs_ntfs *v)
{
    unsigned n = v->idx_size / 512, i;
    int rc;
    if ((rc = usa_seal(v->idx, v->idx_size))) return rc;
    for (i = 0; i < n && !rc; ++i) rc = blk_patch(v, v->idx_lba[i], 0, v->idx + i * 512, 512);
    usa_open(v->idx);
    return rc;
}

/* DOS local time -> NTFS time (100 ns from 1601, UTC) */
static ofs_u64 nt_time(ofs_u16 time, ofs_u16 date, ofs_s16 tz)
{
    ofs_u32 y = 1980 + (date >> 9), m = date >> 5 & 15, d = date & 31, era, yoe, doy, doe, days;
    ofs_u64 t;
    if (m < 1 || m > 12) m = 1;
    if (!d) d = 1;
    /* days from civil (Howard Hinnant), from 1970-01-01 */
    y -= m <= 2;
    era = y / 400; yoe = y - era * 400;
    doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    days = era * 146097 + doe - 719468UL;
    t = (ofs_u64)days * 86400 + (ofs_u32)(time >> 11) * 3600 + (time >> 5 & 63) * 60 + (time & 31) * 2;
    if (tz < 0) t += (ofs_u32)-tz * 60UL; else t -= (ofs_u32)tz * 60UL;   /* to UTC */
    return (t + 11644473600UL) * 10000000UL;
}

/* $LogFile's restart pages (through idx): the later one (by its LSN) must
   say the volume is clean -- no client in use, or the clean flag (as
   ntfs-3g's ntfs_check_logfile takes it).  An empty $LogFile (all 0xFF,
   as mkntfs and ntfs-3g leave it; Windows sets it up anew) is clean. */
static int log_clean(struct ofs_ntfs *v)
{
    struct ofs_ntfs_ent e;
    ofs_u32 at = 0, psize = 4096, p, hi, lo, best_hi = 0, best_lo = 0;
    unsigned pg, ra, clean = 0, any = 0, empty = 0, i;
    ofs_u16 done;
    int rc;
    if ((rc = stat_rec(v, 2, &e))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    if (e.file.nofat) return OFS_NTFS_EROFS;
    for (pg = 0; pg < 2; ++pg, at = psize) {   /* the second at the first's page size */
        v->idx_no = NONE;
        if ((rc = ofs_ntfs_read(v, &e.file, at, v->idx, 512, &done))) return rc;
        if (done < 512) return OFS_NTFS_EROFS;
        if (!memcmp(v->idx, "CHKD", 4)) return OFS_NTFS_EROFS;  /* chkdsk left it */
        if (memcmp(v->idx, "RSTR", 4)) {
            for (i = 0; i < 512 && v->idx[i] == 0xFF; ++i) ;
            empty += i == 512;
            continue;
        }
        p = rd32(v->idx + 0x10);               /* the system page size */
        if (p < 512 || p > OFS_NTFS_MAXREC || (p & (p - 1))) return OFS_NTFS_EROFS;
        if (!pg) psize = p;
        if ((rc = ofs_ntfs_read(v, &e.file, at, v->idx, (ofs_u16)p, &done))) return rc;
        if (done < p || fixup(v->idx, (unsigned)p)) continue;
        ra = rd16(v->idx + 0x18);
        if (ra + 0x10 > p) continue;
        lo = rd32(v->idx + ra); hi = rd32(v->idx + ra + 4);
        if (any && (hi < best_hi || (hi == best_hi && lo <= best_lo))) continue;
        any = 1; best_hi = hi; best_lo = lo;
        clean = rd16(v->idx + ra + 0x0C) == 0xFFFF || (rd16(v->idx + ra + 0x0E) & 2);
    }
    v->idx_no = NONE;
    if (!any) return empty == 2 ? OFS_NTFS_OK : OFS_NTFS_EROFS;
    return clean ? OFS_NTFS_OK : OFS_NTFS_EROFS;
}

static int create_setup(struct ofs_ntfs *v);

int ofs_ntfs_set_write(struct ofs_ntfs *v, ofs_ntfs_write_fn write)
{
    static const char hiber[11] = { 'H','I','B','E','R','F','I','L','S','Y','S' };
    struct ofs_ntfs_ent e;
    struct ofs_ntfs_file root;
    const ofs_u8 *a, *val;
    ofs_u32 len;
    ofs_u16 done;
    int rc;
    v->write = 0;
    if (!write || v->dirty) return OFS_NTFS_EROFS;
    /* NTFS 3.0 and 3.1 only (Windows 2000 and later) */
    if ((rc = load_rec(v, 3, v->rec, &v->rec_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    if (!(a = find_attr(v, v->rec, AT_VINFO, 0)) || !(val = res_value(a, &len)) || len < 12 ||
        val[8] != 3 || val[9] > 1)
        return OFS_NTFS_EROFS;
    v->ver_minor = val[9];
    if ((rc = log_clean(v))) return rc;
    /* hibernated Windows (also its fast startup) keeps the volume open */
    ofs_ntfs_rootdir(v, &root);
    rc = ofs_ntfs_lookup(v, &root, hiber, &e);
    if (!rc && e.file.size >= 4) {
        ofs_u8 h[4];
        if ((rc = ofs_ntfs_read(v, &e.file, 0, h, 4, &done))) return rc;
        if (done == 4 && (!memcmp(h, "hibr", 4) || !memcmp(h, "HIBR", 4))) return OFS_NTFS_EROFS;
    } else if (rc != OFS_NTFS_END && rc != OFS_NTFS_OK) {
        return rc;
    }
    /* the runs of $Bitmap, for allocating (more than four: no allocation) */
    v->bm_nruns = 0;
    if ((rc = load_rec(v, 6, v->rec2, &v->rec2_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    if ((a = find_attr(v, v->rec2, AT_DATA, 0)) && a[8] && !find_attr(v, v->rec2, AT_LIST, 0)) {
        struct ofs_ntfs_run *rs = (struct ofs_ntfs_run *)v->idx;
        unsigned n, i;
        v->idx_no = NONE;
        if (!runs_get(a, rs, &n) && n <= 4 && rd64(a + 0x30) * 8 >= v->clusters) {
            for (i = 0; i < n && rs[i].lcn != NONE; ++i) v->bmr[i] = rs[i];
            if (i == n) v->bm_nruns = (ofs_u8)n;
        }
    }
    v->write = write;
    if ((rc = create_setup(v))) { v->write = 0; return rc; }
    return OFS_NTFS_OK;
}

/* ---- writing, stage 2a: sizes ----
   A file's $DATA in its base record (also with an attribute list, as
   long as $DATA is one attribute there) grows and shrinks: clusters from
   $Bitmap, the runlist written anew in the record (OFS_NTFS_ENOSPACE when
   it does not fit), resident data moved out of the record when it no
   longer fits.  The first change of metadata empties $LogFile (all 0xFF,
   as ntfs-3g does): Windows sets it up anew and replays nothing over it. */

#define MAXRUNS (OFS_NTFS_MAXREC / sizeof(struct ofs_ntfs_run))   /* in idx */

static void wr64(ofs_u8 *p, ofs_u64 x) { wr32(p, (ofs_u32)x); wr32(p + 4, (ofs_u32)(x >> 32)); }
static ofs_u64 rd64(const ofs_u8 *p) { return (ofs_u64)rd32(p + 4) << 32 | rd32(p); }
static ofs_u32 clu_bytes(const struct ofs_ntfs *v) { return 512UL << v->cshift; }

/* the block of $Bitmap with cluster c */
static int bm_sector(struct ofs_ntfs *v, ofs_u32 c, ofs_u8 **s)
{
    ofs_u32 blk = c >> 12, vcn = blk >> v->cshift;
    unsigned i;
    for (i = 0; i < v->bm_nruns; ++i)
        if (vcn >= v->bmr[i].vcn && vcn - v->bmr[i].vcn < v->bmr[i].len) {
            ofs_lba lba = ((ofs_lba)(v->bmr[i].lcn + (vcn - v->bmr[i].vcn)) << v->cshift) +
                          (blk & ((1UL << v->cshift) - 1));
            return (*s = (ofs_u8 *)sector(v, lba)) ? OFS_NTFS_OK : OFS_NTFS_EIO;
        }
    return OFS_NTFS_EBAD;
}

/* n clusters from c in $Bitmap: in use (on) or free */
static int bm_set(struct ofs_ntfs *v, ofs_u32 c, ofs_u32 n, int on)
{
    ofs_u32 blk;
    ofs_u8 *s, m;
    int rc;
    if (c >= v->clusters || n > v->clusters - c) return OFS_NTFS_EBAD;
    while (n) {
        blk = c >> 12;
        if ((rc = bm_sector(v, c, &s))) return rc;
        for (; n && c >> 12 == blk; ++c, --n) {
            m = (ofs_u8)(1u << (c & 7));
            if (!(s[c >> 3 & 511] & m) != !on) {       /* a change */
                if (v->free != NONE) v->free += on ? (ofs_u32)-1 : 1;
                s[c >> 3 & 511] ^= m;
            }
        }
        if ((rc = buf_flush(v))) return rc;
    }
    return OFS_NTFS_OK;
}

#define MINRUN 16                       /* a new extent is looked for this long at least */

/* free clusters for want more of a file whose clusters end at hint: those
   right after it when free (the file goes on in one piece); else, round
   the volume once from hint, the first run of max(want, MINRUN) (so that
   the file can go on after it again), else the longest run there is (runs
   do not wrap).  *lcn, *len (at most want); OFS_NTFS_EFULL: none */
static int bm_find(struct ofs_ntfs *v, ofs_u32 hint, ofs_u32 want, ofs_u32 *lcn, ofs_u32 *len)
{
    ofs_u32 c = hint < v->clusters ? hint : 0, seen, start = 0, run = 0, enough = want > MINRUN ? want : MINRUN;
    ofs_u8 *s;
    int rc, used, first = 1;
    *lcn = 0; *len = 0;
    for (seen = 0; seen <= v->clusters; ++seen) {
        used = 1;
        if (seen < v->clusters) {
            if ((rc = bm_sector(v, c, &s))) return rc;
            used = s[c >> 3 & 511] >> (c & 7) & 1;
        }
        if (!used) {
            if (!run++) start = c;
            if (run == enough || (first && run == want)) { *lcn = start; *len = want; return OFS_NTFS_OK; }
        }
        if ((used || c + 1 == v->clusters) && run) {  /* a run ends */
            if (first) { *lcn = start; *len = run; return OFS_NTFS_OK; }   /* right after the file */
            if (run > *len) { *lcn = start; *len = run; }
            run = 0;
        }
        first = first && !used;
        if (++c == v->clusters) c = 0;
    }
    if (*len > want) *len = want;
    return *len ? OFS_NTFS_OK : OFS_NTFS_EFULL;
}

/* the runs of the non-resident attribute a into rs (*n of them) */
static int runs_get(const ofs_u8 *a, struct ofs_ntfs_run *rs, unsigned *n)
{
    const ofs_u8 *rl = a + rd16(a + 0x20), *end = a + rd32(a + 4);
    ofs_u32 cur = rd32(a + 0x10), lcn = 0, len;
    ofs_s32 delta;
    unsigned ln, on, i;
    *n = 0;
    if (rd16(a + 0x20) > rd32(a + 4)) return OFS_NTFS_EBAD;
    while (rl < end && *rl) {
        ln = *rl & 15; on = *rl >> 4;
        if (!ln || ln > 8 || on > 8 || rl + 1 + ln + on > end) return OFS_NTFS_EBAD;
        ++rl;
        for (len = 0, i = 0; i < ln; ++i) if (i < 4) len |= (ofs_u32)rl[i] << (8 * i);
        rl += ln;
        if (*n == MAXRUNS) return OFS_NTFS_ENOSPACE;
        rs[*n].vcn = cur; rs[*n].len = len; rs[*n].lcn = NONE;
        if (on) {
            for (delta = 0, i = 0; i < on && i < 4; ++i) delta |= (ofs_s32)((ofs_u32)rl[i] << (8 * i));
            if (on < 4 && (rl[on - 1] & 0x80)) delta |= (ofs_s32)(NONE << (8 * on));
            rl += on;
            lcn += (ofs_u32)delta;
            rs[*n].lcn = lcn;
        }
        cur += len;
        ++*n;
    }
    return OFS_NTFS_OK;
}

/* bytes of a signed number, as the mapping pairs store it */
static unsigned sbytes(ofs_s64 x)
{
    unsigned n = 1;
    while (n < 8 && (x < -((ofs_s64)1 << (8 * n - 1)) || x >= (ofs_s64)1 << (8 * n - 1))) ++n;
    return n;
}

/* the mapping pairs of rs into out (out 0: only counted); their bytes
   with the closing 0 */
static unsigned runs_put(const struct ofs_ntfs_run *rs, unsigned n, ofs_u8 *out)
{
    unsigned i, p = 0, ln, on, k;
    ofs_s64 prev = 0, d = 0;
    for (i = 0; i < n; ++i) {
        ln = sbytes((ofs_s64)rs[i].len);
        on = 0;
        if (rs[i].lcn != NONE) { d = (ofs_s64)rs[i].lcn - prev; on = sbytes(d); prev = rs[i].lcn; }
        if (out) {
            out[p] = (ofs_u8)(on << 4 | ln);
            for (k = 0; k < ln; ++k) out[p + 1 + k] = (ofs_u8)((ofs_u64)rs[i].len >> (8 * k));
            for (k = 0; k < on; ++k) out[p + 1 + ln + k] = (ofs_u8)((ofs_u64)d >> (8 * k));
        }
        p += 1 + ln + on;
    }
    if (out) out[p] = 0;
    return p + 1;
}

/* attribute a of record b becomes nlen bytes long (a multiple of 8): what
   follows it moves; OFS_NTFS_ENOSPACE when the record has no room */
static int attr_resize(struct ofs_ntfs *v, ofs_u8 *b, ofs_u8 *a, ofs_u32 nlen)
{
    ofs_u32 olen = rd32(a + 4), used = rd32(b + 0x18), alloc = rd32(b + 0x1C), at = (ofs_u32)(a - b);
    if (alloc > v->rec_size || used > alloc || at + olen > used) return OFS_NTFS_EBAD;
    if (used - olen + nlen > alloc) return OFS_NTFS_ENOSPACE;
    memmove(a + nlen, a + olen, used - at - olen);
    if (nlen > olen) memset(a + olen, 0, nlen - olen);
    wr32(a + 4, nlen);
    wr32(b + 0x18, used - olen + nlen);
    return OFS_NTFS_OK;
}

/* the runs of the non-resident attribute a (lowest VCN 0) and its sizes */
static int put_runs(struct ofs_ntfs *v, ofs_u8 *b, ofs_u8 *a, const struct ofs_ntfs_run *rs, unsigned n,
                    ofs_u64 size, ofs_u64 init)
{
    ofs_u32 mpoff = rd16(a + 0x20), bytes = runs_put(rs, n, 0), total = 0, real = 0;
    unsigned i;
    int rc;
    for (i = 0; i < n; ++i) { total += rs[i].len; if (rs[i].lcn != NONE) real += rs[i].len; }
    if ((rc = attr_resize(v, b, a, (mpoff + bytes + 7) & ~7UL))) return rc;
    runs_put(rs, n, a + mpoff);
    wr64(a + 0x10, 0);
    wr64(a + 0x18, total ? (ofs_u64)total - 1 : ~(ofs_u64)0);
    wr64(a + 0x28, (ofs_u64)total * clu_bytes(v));
    wr64(a + 0x30, size);
    wr64(a + 0x38, init);
    if (mpoff >= 0x48 && rd16(a + 0x0C) & 0x8000)  /* sparse: the clusters it has */
        wr64(a + 0x40, (ofs_u64)real * clu_bytes(v));
    return OFS_NTFS_OK;
}

/* $LogFile emptied (once a mount), before the first change of metadata */
static int log_reset(struct ofs_ntfs *v)
{
    static ofs_u8 fill[512];
    struct ofs_ntfs_ent e;
    struct ofs_ntfs_run r;
    const ofs_u8 *a;
    ofs_u32 blk, nblk, vcn;
    ofs_lba lba;
    int rc;
    if (v->log_reset) return OFS_NTFS_OK;
    memset(fill, 0xFF, sizeof(fill));
    if ((rc = stat_rec(v, 2, &e))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    if (e.file.nofat) return OFS_NTFS_EBAD;
    nblk = (ofs_u32)((e.file.size + 511) >> 9);
    for (blk = 0; blk < nblk; ++blk) {
        vcn = blk >> v->cshift;
        if ((rc = data_attr(v, 2, SEL_NONE, vcn, &a))) return rc;
        if (!a[8] || (rc = attr_run(a, vcn, &r))) return rc ? rc : OFS_NTFS_EBAD;
        if (r.lcn == NONE) continue;
        lba = ((ofs_lba)(r.lcn + (vcn - r.vcn)) << v->cshift) + (blk & ((1UL << v->cshift) - 1));
        if ((rc = blk_patch(v, lba, 0, fill, 512))) return rc;
    }
    v->log_reset = 1;
    return OFS_NTFS_OK;
}

/* The entries of record no in the index of directory dir (root and
   blocks): their duplicated information -- the times and attributes of
   si (a $STANDARD_INFORMATION value), the sizes -- as Windows keeps it
   there for DIR, with ext the EA size too.  Every entry: the Win32
   and the DOS name. */
static int dup_info(struct ofs_ntfs *v, ofs_u32 dir, ofs_u32 no, const ofs_u8 *si, ofs_u64 alloc, ofs_u64 size,
                    const ofs_u32 *ext)
{
    const ofs_u8 *a, *val;
    ofs_u8 *base, *p, *key;
    ofs_u32 len, first, used, off, elen, k;
    int rc, changed, blk;
    for (blk = -1;; ++blk) {
        if (blk < 0) {
            if ((rc = ext_attr(v, dir, AT_IROOT, 1, 0, v->rec, &v->rec_no, &a)))
                return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
            if (!(val = res_value(a, &len)) || len < 32) return OFS_NTFS_EBAD;
            base = (ofs_u8 *)val + 16;
            if (rd32(base + 4) > len - 16) return OFS_NTFS_EBAD;
        } else {
            rc = load_idx(v, dir, (ofs_u32)blk);
            if (rc == OFS_NTFS_END) return OFS_NTFS_OK;
            if (rc == UNUSED) continue;
            if (rc) return rc;
            base = v->idx + 24;
            if (rd32(base + 4) > (ofs_u32)v->idx_size - 24) return OFS_NTFS_EBAD;
        }
        first = rd32(base); used = rd32(base + 4);
        changed = 0;
        for (off = first; off + 16 <= used; off += elen) {
            p = base + off;
            elen = rd16(p + 8);
            if (elen < 16 || off + elen > used) return OFS_NTFS_EBAD;
            if (rd16(p + 12) & 2) break;        /* the last entry */
            if (rd32(p) != no || rd16(p + 4) || rd16(p + 10) < 0x42 || 16u + rd16(p + 10) > elen) continue;
            key = p + 16;
            for (k = 0; k < 32; ++k) key[8 + k] = si[k];   /* created, written, changed, read */
            wr64(key + 0x28, alloc);
            wr64(key + 0x30, size);
            wr32(key + 0x38, (rd32(key + 0x38) & F_DIR) | (rd32(si + 0x20) & ~F_DIR));
            if (ext) wr32(key + 0x3C, *ext);
            changed = 1;
        }
        if (changed && (rc = blk < 0 ? write_rec(v, v->rec_no, v->rec) : write_idx(v))) return rc;
    }
}

/* what ofs_ntfs_set_time/_attr change in $STANDARD_INFORMATION */
struct si_change {
    int at;                      /* a time's offset there, -1: none */
    ofs_u16 time, date;
    ofs_u8 cs10;
    int attr;                    /* the attributes (RDONLY, HIDDEN, SYSTEM, ARCH), -1: as they are */
};

static int finish_si(struct ofs_ntfs *v, struct ofs_ntfs_file *f, ofs_u16 time, ofs_u16 date, int sizes,
                     const struct si_change *c, const ofs_u32 *ext);

/* $STANDARD_INFORMATION (the time written, the archive bit) and, with
   sizes, the sizes of the $FILE_NAMEs of the base record no (in rec2), the
   record written; then the entries in the directories (dup_info) */
static int finish(struct ofs_ntfs *v, struct ofs_ntfs_file *f, ofs_u16 time, ofs_u16 date, int sizes)
{
    return finish_si(v, f, time, date, sizes, 0, 0);
}

/* the same, or with c the change asked for instead of the write's; with
   ext the (unpacked) EA size into the $FILE_NAMEs and entries (not for a
   reparse point, whose tag is there) */
static int finish_si(struct ofs_ntfs *v, struct ofs_ntfs_file *f, ofs_u16 time, ofs_u16 date, int sizes,
                     const struct si_change *c, const ofs_u32 *ext)
{
    ofs_u8 *val, *b, si[0x24];
    const ofs_u8 *a, *d;
    ofs_u32 len, alen, parent[4];
    ofs_u64 t, alloc = 0, size = f->size;
    unsigned np = 0, i;
    int rc;
    if ((rc = load_rec(v, f->first, v->rec2, &v->rec2_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    b = v->rec2;
    if (!(a = find_attr(v, b, AT_STD, 0)) || !(val = (ofs_u8 *)res_value(a, &len)) || len < 36)
        return OFS_NTFS_EBAD;
    if (c) {
        if (c->at >= 0) wr64(val + c->at, nt_time(c->time, c->date, v->tz) + (ofs_u64)c->cs10 * 100000UL);
        if (c->attr >= 0)
            wr32(val + 0x20, (rd32(val + 0x20) & ~(ofs_u32)0x27) | ((ofs_u32)c->attr & 0x27));
    } else {
        if (date) {
            t = nt_time(time, date, v->tz);
            wr64(val + 0x08, t);                /* written */
            wr64(val + 0x10, t);                /* record changed */
        }
        if (!(rd16(b + 0x16) & 2)) wr32(val + 0x20, rd32(val + 0x20) | OFS_NTFS_ARCH);   /* files only */
    }
    memcpy(si, val, 0x24);
    if (rd32(si + 0x20) & 0x400) ext = 0;      /* a reparse point */
    if ((d = find_attr(v, b, AT_DATA, 0)))
        alloc = d[8] ? rd64(d + 0x28) : (rd32(d + 0x10) + 7) & ~7UL;
    /* a stream's: the $FILE_NAMEs and entries keep the unnamed data's
       sizes (as Windows keeps them) */
    if (f->sname) size = !d ? 0 : d[8] ? rd64(d + 0x30) : rd32(d + 0x10);
    for (a = b + rd16(b + 0x14); a + 0x18 <= b + v->rec_size && rd32(a) != AT_END; a += alen) {
        alen = rd32(a + 4);
        if (alen < 0x18 || alen > (ofs_u32)(b + v->rec_size - a)) return OFS_NTFS_EBAD;
        if (rd32(a) == AT_FNAME && (val = (ofs_u8 *)res_value(a, &len)) && len >= 0x42) {
            if (sizes) {
                wr64(val + 0x28, alloc);
                wr64(val + 0x30, size);
            }
            if (ext) wr32(val + 0x3C, *ext);
            if (!rd16(val + 4) && np < 4 && (!np || parent[np - 1] != rd32(val))) parent[np++] = rd32(val);
        }
    }
    if ((rc = write_rec(v, f->first, b))) return rc;
    for (i = 0; i < np; ++i)
        if ((rc = dup_info(v, parent[i], f->first, si, alloc, size, ext))) return rc;
    return OFS_NTFS_OK;
}

/* the unnamed $DATA of the base record of f, as one attribute there, in
   rec2: *pa */
static int base_data(struct ofs_ntfs *v, struct ofs_ntfs_file *f, ofs_u8 **pa)
{
    const ofs_u8 *a;
    int rc;
    if ((rc = data_attr(v, f->first, f->sname, 0, &a))) return rc;
    if (v->rec2_no != f->first) return OFS_NTFS_ENOSPACE;   /* in an extension record */
    if (a[8] && (rd32(a + 0x10) || rd32(a + 0x14) ||
                 rd64(a + 0x18) + 1 != (rd64(a + 0x28) >> (9 + v->cshift))))
        return OFS_NTFS_ENOSPACE;                          /* more extents */
    *pa = (ofs_u8 *)a;
    return OFS_NTFS_OK;
}

/* clusters for runs rs[*n..] until they cover need clusters, from hint on */
static int grow_runs(struct ofs_ntfs *v, struct ofs_ntfs_run *rs, unsigned *n, ofs_u32 have, ofs_u32 need)
{
    ofs_u32 lcn, len, hint = v->bm_hint;
    unsigned i;
    int rc;
    for (i = *n; i--;)                          /* after the last cluster it has */
        if (rs[i].lcn != NONE) { hint = rs[i].lcn + rs[i].len; break; }
    while (have < need) {
        if ((rc = bm_find(v, hint, need - have, &lcn, &len))) return rc;
        if ((rc = bm_set(v, lcn, len, 1))) return rc;
        if (*n && rs[*n - 1].lcn != NONE && rs[*n - 1].lcn + rs[*n - 1].len == lcn) {
            rs[*n - 1].len += len;
        } else {
            if (*n == MAXRUNS) { bm_set(v, lcn, len, 0); return OFS_NTFS_ENOSPACE; }
            rs[*n].vcn = have; rs[*n].len = len; rs[*n].lcn = lcn;
            ++*n;
        }
        have += len;
        hint = v->bm_hint = lcn + len;
    }
    return OFS_NTFS_OK;
}

/* the clusters of rs from cluster keep on freed, rs cut there */
static int cut_runs(struct ofs_ntfs *v, struct ofs_ntfs_run *rs, unsigned *n, ofs_u32 keep)
{
    unsigned i;
    ofs_u32 off;
    int rc;
    for (i = 0; i < *n; ++i) {
        if (rs[i].vcn + rs[i].len <= keep) continue;
        off = keep > rs[i].vcn ? keep - rs[i].vcn : 0;
        if (rs[i].lcn != NONE && (rc = bm_set(v, rs[i].lcn + off, rs[i].len - off, 0))) return rc;
        rs[i].len = off;
    }
    while (*n && !rs[*n - 1].len) --*n;
    return OFS_NTFS_OK;
}

int ofs_ntfs_set_time(struct ofs_ntfs *v, struct ofs_ntfs_file *f, unsigned which, ofs_u16 time, ofs_u16 date,
                      ofs_u8 cs10)
{
    struct si_change c;
    if (!v->write) return OFS_NTFS_EROFS;
    if (which != OFS_NTFS_CREATED && which != OFS_NTFS_WRITTEN && which != OFS_NTFS_READ) return OFS_NTFS_EBAD;
    c.at = (int)which; c.time = time; c.date = date; c.cs10 = cs10; c.attr = -1;
    return finish_si(v, f, 0, 0, 0, &c, 0);
}

int ofs_ntfs_set_attr(struct ofs_ntfs *v, struct ofs_ntfs_file *f, ofs_u8 attr)
{
    struct si_change c;
    if (!v->write) return OFS_NTFS_EROFS;
    c.at = -1; c.time = c.date = 0; c.cs10 = 0; c.attr = attr & 0x27;
    return finish_si(v, f, 0, 0, 0, &c, 0);
}

int ofs_ntfs_resize(struct ofs_ntfs *v, struct ofs_ntfs_file *f, ofs_fsize size, ofs_u16 time, ofs_u16 date)
{
    struct ofs_ntfs_run *rs = (struct ofs_ntfs_run *)v->idx;
    ofs_u32 cb = clu_bytes(v), have, need, vlen, voff, i, nh;
    ofs_u64 init;
    unsigned n = 0, nl;
    ofs_u8 *a, *val, blk[512];
    int rc;
    if (!v->write) return OFS_NTFS_EROFS;
    if (f->root || f->first < 16) return OFS_NTFS_EROFS;
    if (f->nofat == 2 || f->nofat == 3) return OFS_NTFS_ECOMP;
    if (!v->bm_nruns) return OFS_NTFS_ENOSPACE;
    if (size == f->size) return OFS_NTFS_OK;
    if ((rc = log_reset(v))) return rc;
    if ((rc = base_data(v, f, &a))) return rc;
    v->idx_no = NONE;                           /* idx holds the runs */
    need = (ofs_u32)(((ofs_u64)size + cb - 1) / cb);
    if (!a[8]) {                                /* resident */
        voff = rd16(a + 0x14); vlen = rd32(a + 0x10);
        if (voff + vlen > rd32(a + 4)) return OFS_NTFS_EBAD;
        if ((ofs_u64)size <= v->rec_size &&
            attr_resize(v, v->rec2, a, (voff + (ofs_u32)size + 7) & ~7UL) == OFS_NTFS_OK) {
            if ((ofs_u32)size > vlen) memset(a + voff + vlen, 0, (ofs_u32)size - vlen);
            wr32(a + 0x10, (ofs_u32)size);
            f->valid = f->size = size;
            return finish(v, f, time, date, 1);
        }
        /* out of the record: its value into clusters of its own */
        if ((rc = grow_runs(v, rs, &n, 0, need))) { cut_runs(v, rs, &n, 0); return rc; }
        val = a + voff;
        for (i = 0; i < vlen; i += 512) {
            ofs_u32 k = vlen - i < 512 ? vlen - i : 512, c = i / cb, j;
            ofs_lba lba;
            for (j = 0; j < n && !(c >= rs[j].vcn && c - rs[j].vcn < rs[j].len); ++j) ;
            memcpy(blk, val + i, k);
            memset(blk + k, 0, 512 - k);
            lba = ((ofs_lba)(rs[j].lcn + (c - rs[j].vcn)) << v->cshift) + ((i >> 9) & ((1UL << v->cshift) - 1));
            if ((rc = blk_patch(v, lba, 0, blk, 512))) { cut_runs(v, rs, &n, 0); return rc; }
        }
        /* the attribute becomes non-resident: header 0x40, its name (a
           stream's), then the runs */
        nl = a[9];
        if (nl) memcpy(blk, a + rd16(a + 0x0A), 2 * nl);   /* the value is out: blk is free */
        nh = 0x40 + ((2UL * nl + 7) & ~7UL);
        if ((rc = attr_resize(v, v->rec2, a, nh + 8))) { cut_runs(v, rs, &n, 0); return rc; }
        memset(a + 0x10, 0, nh + 8 - 0x10);
        a[8] = 1;
        if (nl) memcpy(a + 0x40, blk, 2 * nl);
        wr16(a + 0x0A, 0x40);
        wr16(a + 0x20, (ofs_u16)nh);
        if ((rc = put_runs(v, v->rec2, a, rs, n, size, vlen))) {
            v->rec2_no = NONE;                  /* the record in memory is spoilt: read again */
            cut_runs(v, rs, &n, 0);
            return rc;
        }
        f->nofat = 0; f->rlen = 0;
        f->size = size; f->valid = vlen;
        return finish(v, f, time, date, 1);
    }
    if ((rc = runs_get(a, rs, &n))) return rc;
    for (have = 0, i = 0; i < n; ++i) have += rs[i].len;
    init = rd64(a + 0x38);
    if (need > have) {
        if ((rc = grow_runs(v, rs, &n, have, need)) ||
            (rc = put_runs(v, v->rec2, a, rs, n, size, init))) {
            cut_runs(v, rs, &n, have);          /* the new clusters free again */
            v->rec2_no = NONE;
            return rc;
        }
    } else {
        if ((ofs_u64)size < init) init = size;
        if (need < have && (rc = cut_runs(v, rs, &n, need))) return rc;
        if ((rc = put_runs(v, v->rec2, a, rs, n, size, init))) { v->rec2_no = NONE; return rc; }
    }
    f->size = size;
    if (f->valid > size) f->valid = size;
    f->rlen = 0;
    return finish(v, f, time, date, 1);
}

int ofs_ntfs_write(struct ofs_ntfs *v, struct ofs_ntfs_file *f, ofs_fsize off, const void OFS_FAR *buf,
                   ofs_u16 len, ofs_u16 *done, ofs_u16 time, ofs_u16 date)
{
    static const ofs_u8 zeros[512];
    const ofs_u8 OFS_FAR *in8 = (const ofs_u8 OFS_FAR *)buf;
    const ofs_u8 *a;
    ofs_u8 *val, *ba;
    ofs_u32 vlen, sec, vcn;
    struct ofs_ntfs_run r;
    unsigned in, n;
    ofs_fsize pos, end;
    ofs_lba lba;
    int rc, zero;
    *done = 0;
    if (!v->write) return OFS_NTFS_EROFS;
    if (f->root || f->first < 16) return OFS_NTFS_EROFS;
    if (f->nofat == 2 || f->nofat == 3) return OFS_NTFS_ECOMP;
    if (!len) return OFS_NTFS_OK;
    if (off > f->size || len > f->size - off) {     /* past the end: the file grows first */
        if ((rc = ofs_ntfs_resize(v, f, off + len, time, date))) return rc;
    }
    if (f->nofat == 1) {                            /* resident: in the record */
        if ((rc = data_attr(v, f->first, f->sname, 0, &a))) return rc;
        if (!(val = (ofs_u8 *)res_value(a, &vlen)) || off + len > vlen) return OFS_NTFS_EBAD;
        fmemcpy(val + (unsigned)off, in8, len);
        if ((rc = write_rec(v, v->rec2_no, v->rec2))) return rc;
        *done = len;
        return finish(v, f, time, date, 0);
    }
    /* from the initialized size on: zeros up to off first */
    pos = off < f->valid ? off : f->valid;
    end = off + len;
    if (end > f->valid && (rc = log_reset(v))) return rc;
    while (pos < end) {
        zero = pos < off;
        in = (unsigned)pos & 511;
        n = 512 - in;
        if (zero ? n > off - pos : n > end - pos) n = (unsigned)(zero ? off - pos : end - pos);
        sec = (ofs_u32)(pos >> 9);
        vcn = sec >> v->cshift;
        if (!f->rlen || vcn < f->idx || vcn - f->idx >= f->rlen) {
            if ((rc = data_attr(v, f->first, f->sname, vcn, &a))) return rc;
            if (!a[8]) return OFS_NTFS_EBAD;
            if ((rc = attr_run(a, vcn, &r))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
            f->idx = r.vcn; f->clu = r.lcn; f->rlen = r.len;
        }
        if (f->clu == NONE) {                       /* a hole: not yet */
            if (zero || !*done) return OFS_NTFS_ENOSPACE;
            break;
        }
        lba = ((ofs_lba)(f->clu + (vcn - f->idx)) << v->cshift) + (sec & ((1UL << v->cshift) - 1));
        if ((rc = blk_patch(v, lba, in, zero ? zeros : in8, n))) return rc;
        pos += n;
        if (!zero) { in8 += n; *done += (ofs_u16)n; }
    }
    if (pos > f->valid) {                           /* the initialized size follows */
        if ((rc = base_data(v, f, &ba))) return rc;
        wr64(ba + 0x38, (ofs_u64)pos);
        f->valid = pos;
    }
    return finish(v, f, time, date, 0);
}

/* ---- writing, stage 2b: creating ----
   A new file or directory gets a free MFT record (by $MFT's $BITMAP, from
   record 24 on as Windows and ntfs-3g keep 16-23 for $MFT's own extension
   records; $MFT grows by 16 records when none is free) and an entry in its
   directory's index.  The index is a B-tree ordered by the volume's
   $UpCase (COLLATION_FILE_NAME: case-insensitively, then exactly): the
   entry goes into its leaf; a full index block is split at its middle,
   the middle entry going up into the node above with the new block (the
   lower half) as its child; a full root (in the directory's record) moves
   into an index block of its own, the root keeping only its last entry
   pointing there ($INDEX_ALLOCATION and $BITMAP made when the directory
   has none).  Writes in that order: the record before the entry, a new
   block before the node pointing to it -- a power loss leaves at worst a
   record or a block nothing names (the check finds them).
   The name is a Win32 one, or a Win32-and-DOS one when it is a valid 8.3
   name in capitals; no DOS name of its own is made (as ntfs-3g does, and
   Windows with 8.3 names off).  The new file has its directory's security
   ($STANDARD_INFORMATION's security id); $MFTMirr gets record 0 too. */

#define ENTMAX    OFS_NTFS_ENTMAX
#define DEPTH     8                     /* index levels */
#define MFT_FIRST 24                    /* the first record for files */
#define MFT_GROW  16                    /* records $MFT grows by */
#define NOSUB     (~(ofs_u64)0)
#define UPNONE    0xFFFFU

static const ofs_u8 i30[8] = { '$', 0, 'I', 0, '3', 0, '0', 0 };

/* block blk (256 units) of $UpCase into dst */
static int up_load(struct ofs_ntfs *v, unsigned blk, ofs_u8 *dst)
{
    ofs_u32 vcn = (ofs_u32)blk >> v->cshift;
    unsigned i;
    for (i = 0; i < v->up_nruns; ++i)
        if (vcn >= v->upr[i].vcn && vcn - v->upr[i].vcn < v->upr[i].len)
            return blk_read(v, ((ofs_lba)(v->upr[i].lcn + (vcn - v->upr[i].vcn)) << v->cshift) +
                               (blk & ((1UL << v->cshift) - 1)), dst);
    return OFS_NTFS_EBAD;
}

/* c in capitals, by the volume's $UpCase */
static int up(struct ofs_ntfs *v, ofs_u16 c, ofs_u16 *u)
{
    unsigned blk = c >> 8;
    int rc;
    if (!blk) { *u = rd16(v->up0 + 2 * c); return OFS_NTFS_OK; }
    if (v->up_blk != blk) {
        v->up_blk = UPNONE;
        if ((rc = up_load(v, blk, v->up1))) return rc;
        v->up_blk = (ofs_u16)blk;
    }
    *u = rd16(v->up1 + 2 * (c & 255));
    return OFS_NTFS_OK;
}

/* $MFTMirr and $UpCase, at ofs_ntfs_set_write (neither known: no creating) */
static int create_setup(struct ofs_ntfs *v)
{
    struct ofs_ntfs_run *rs = (struct ofs_ntfs_run *)v->idx;
    const ofs_u8 *b, *a;
    unsigned n, i;
    int rc;
    v->up_nruns = 0; v->mirr_n = 0; v->up_blk = UPNONE;
    if (!(b = sector(v, 0))) return OFS_NTFS_EIO;
    if (rd32(b + 0x3C)) return OFS_NTFS_OK;
    v->mirr_lcn = rd32(b + 0x38);
    v->mirr_n = (ofs_u8)(clu_bytes(v) <= 4UL * v->rec_size ? 4 : clu_bytes(v) / v->rec_size);
    if ((rc = load_rec(v, 10, v->rec2, &v->rec2_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    if (!(a = find_attr(v, v->rec2, AT_DATA, 0)) || !a[8] || rd64(a + 0x38) < 131072UL) return OFS_NTFS_OK;
    v->idx_no = NONE;
    if (runs_get(a, rs, &n) || n > 4) return OFS_NTFS_OK;
    for (i = 0; i < n; ++i) {
        if (rs[i].lcn == NONE) return OFS_NTFS_OK;
        v->upr[i] = rs[i];
    }
    v->up_nruns = (ofs_u8)n;
    if ((rc = up_load(v, 0, v->up0))) v->up_nruns = 0;
    return rc;
}

/* COLLATION_FILE_NAME of the $FILE_NAME keys k1 and k2: *r < 0, 0, > 0;
   *ic: equal case-insensitively */
static int fn_cmp(struct ofs_ntfs *v, const ofs_u8 *k1, const ofs_u8 *k2, int *r, int *ic)
{
    unsigned n1 = k1[0x40], n2 = k2[0x40], n = n1 < n2 ? n1 : n2, i, pass;
    ofs_u16 a, b;
    int rc;
    *ic = 0;
    for (pass = 0; pass < 2; ++pass) {
        for (i = 0; i < n; ++i) {
            a = rd16(k1 + 0x42 + 2 * i); b = rd16(k2 + 0x42 + 2 * i);
            if (!pass && ((rc = up(v, a, &a)) || (rc = up(v, b, &b)))) return rc;
            if (a != b) { *r = a < b ? -1 : 1; return OFS_NTFS_OK; }
        }
        if (n1 != n2) { *r = n1 < n2 ? -1 : 1; return OFS_NTFS_OK; }
        *ic = 1;
    }
    *r = 0;
    return OFS_NTFS_OK;
}

/* 3: a valid 8.3 name in capitals (Win32 and DOS), 1: a Win32 name, -1: not valid */
static int name_ns(const ofs_u16 *s, unsigned len)
{
    static const char dos[] = "!#$%&'()-@^_`{}~";
    unsigned i, dot = len;
    int d = 1;
    ofs_u16 c;
    if (!len || len > 255 || s[len - 1] == '.' || s[len - 1] == ' ') return -1;
    for (i = 0; i < len; ++i) {
        c = s[i];
        if (c < 0x20 || c == '"' || c == '*' || c == '/' || c == ':' || c == '<' || c == '>' ||
            c == '?' || c == '\\' || c == '|') return -1;
        if (c == '.') {
            if (dot != len) d = 0;
            dot = i;
        } else if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || (c < 0x80 && strchr(dos, (char)c)))) {
            d = 0;
        }
    }
    if (!dot || dot > 8 || (dot < len && len - dot - 1 > 3)) d = 0;
    return d ? 3 : 1;
}

/* the index of a block (number) and its VCN (clusters, or 512 bytes when
   a cluster is larger than an index block) */
static unsigned vbits(const struct ofs_ntfs *v) { return clu_bytes(v) <= v->idx_size ? v->cshift + 9u : 9u; }
static ofs_u32 blk_of(const struct ofs_ntfs *v, ofs_u64 vcn) { return (ofs_u32)((vcn << vbits(v)) / v->idx_size); }
static ofs_u64 vcn_of(const struct ofs_ntfs *v, ofs_u32 k) { return ((ofs_u64)k * v->idx_size) >> vbits(v); }

/* a new attribute of type, len bytes (zeros but its type, length and id),
   into record b at its place by type */
static int attr_insert(struct ofs_ntfs *v, ofs_u8 *b, ofs_u32 type, ofs_u32 len, ofs_u8 **pa)
{
    ofs_u32 used = rd32(b + 0x18), alloc = rd32(b + 0x1C), at = rd16(b + 0x14), alen;
    if (alloc > v->rec_size || used > alloc) return OFS_NTFS_EBAD;
    if (used + len > alloc) return OFS_NTFS_ENOSPACE;
    for (; at + 8 <= used && rd32(b + at) != AT_END && rd32(b + at) <= type; at += alen) {
        alen = rd32(b + at + 4);
        if (alen < 0x18 || at + alen > used) return OFS_NTFS_EBAD;
    }
    if (at + 8 > used) return OFS_NTFS_EBAD;
    memmove(b + at + len, b + at, used - at);
    memset(b + at, 0, len);
    wr32(b + at, type);
    wr32(b + at + 4, len);
    wr16(b + at + 0x0E, rd16(b + 0x28));        /* the next attribute id */
    wr16(b + 0x28, (ofs_u16)(rd16(b + 0x28) + 1));
    wr32(b + 0x18, used + len);
    *pa = b + at;
    return OFS_NTFS_OK;
}

/* the non-resident attribute a of record b (all of it there, from VCN 0)
   grows to size bytes: clusters added when its allocation is smaller
   (runs in idx), the bytes from its initialized size on zeroed when zero;
   size and initialized size set */
static int nr_grow(struct ofs_ntfs *v, ofs_u8 *b, ofs_u8 *a, ofs_u64 size, int zero)
{
    static const ofs_u8 zeros[512];
    struct ofs_ntfs_run *rs = (struct ofs_ntfs_run *)v->idx;
    ofs_u32 cb = clu_bytes(v), have = 0, need, c, k;
    ofs_u64 pos;
    unsigned n = 0, i;
    int rc;
    if (!a[8] || rd64(a + 0x10)) return OFS_NTFS_EBAD;
    if (rd64(a + 0x28) && rd64(a + 0x18) + 1 != rd64(a + 0x28) / cb) return OFS_NTFS_ENOSPACE;
    v->idx_no = NONE;
    if ((rc = runs_get(a, rs, &n))) return rc;
    for (i = 0; i < n; ++i) {
        if (rs[i].lcn == NONE) return OFS_NTFS_ENOSPACE;
        have += rs[i].len;
    }
    need = (ofs_u32)((size + cb - 1) / cb);
    if (need > have && (rc = grow_runs(v, rs, &n, have, need))) { cut_runs(v, rs, &n, have); return rc; }
    for (pos = rd64(a + 0x38); zero && pos < size; pos += k) {
        c = (ofs_u32)(pos / cb);
        for (i = 0; i < n && !(c >= rs[i].vcn && c - rs[i].vcn < rs[i].len); ++i) ;
        if (i == n) return OFS_NTFS_EBAD;
        k = 512 - ((unsigned)pos & 511);
        if (k > size - pos) k = (ofs_u32)(size - pos);
        if ((rc = blk_patch(v, ((ofs_lba)(rs[i].lcn + (c - rs[i].vcn)) << v->cshift) +
                               (ofs_u32)((pos >> 9) & ((1UL << v->cshift) - 1)), (unsigned)pos & 511, zeros, k)))
            return rc;
    }
    if ((rc = put_runs(v, b, a, rs, n, size, size))) { cut_runs(v, rs, &n, have); return rc; }
    return OFS_NTFS_OK;
}

/* the run cache of $MFT from its $DATA a */
static int mft_runs(struct ofs_ntfs *v, const ofs_u8 *a)
{
    struct ofs_ntfs_run r;
    ofs_u32 vcn, end = rd32(a + 0x18) + 1;
    v->mft_nruns = 0; v->mft_next = 1;
    for (vcn = 0; vcn < end && v->mft_nruns < OFS_NTFS_MFTRUNS; vcn = r.vcn + r.len) {
        if (attr_run(a, vcn, &r) || r.lcn == NONE) return OFS_NTFS_EBAD;
        v->mft[v->mft_nruns++] = r;
    }
    return OFS_NTFS_OK;
}

/* the bit of record no in $MFT's $BITMAP (record 0 in rec2): on or off */
static int mft_bit(struct ofs_ntfs *v, ofs_u32 no, int on)
{
    ofs_u8 *bm, *s;
    ofs_u32 len;
    ofs_lba lba;
    int rc;
    if ((rc = load_rec(v, 0, v->rec2, &v->rec2_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    if (!(bm = (ofs_u8 *)find_attr(v, v->rec2, AT_BITMAP, 0))) return OFS_NTFS_EBAD;
    if (!bm[8]) {
        if (!(s = (ofs_u8 *)res_value(bm, &len)) || no / 8 >= len) return OFS_NTFS_EBAD;
        if (on) s[no >> 3] |= (ofs_u8)(1u << (no & 7)); else s[no >> 3] &= (ofs_u8)~(1u << (no & 7));
        return write_rec(v, 0, v->rec2);
    }
    if (no / 8 >= rd64(bm + 0x38)) return OFS_NTFS_EBAD;
    if ((rc = attr_sector(v, bm, no >> 12, &lba))) return rc;
    if (lba == NOBUF || !(s = (ofs_u8 *)sector(v, lba))) return lba == NOBUF ? OFS_NTFS_EBAD : OFS_NTFS_EIO;
    if (on) s[no >> 3 & 511] |= (ofs_u8)(1u << (no & 7)); else s[no >> 3 & 511] &= (ofs_u8)~(1u << (no & 7));
    return buf_flush(v);
}

/* $MFT grows by MFT_GROW records (a cluster at least), formatted empty;
   its $BITMAP first, so that it always covers the records */
static int mft_grow(struct ofs_ntfs *v)
{
    ofs_u8 *b = v->rec2, *d, *bm, *r = v->rec, *val;
    ofs_u32 rs = v->rec_size, cb = clu_bytes(v), old, nrec, i, bytes, len, first;
    ofs_u64 size;
    int rc;
    if ((rc = load_rec(v, 0, b, &v->rec2_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    if (!(d = (ofs_u8 *)find_attr(v, b, AT_DATA, 0)) || !d[8] || !(bm = (ofs_u8 *)find_attr(v, b, AT_BITMAP, 0)))
        return OFS_NTFS_ENOSPACE;
    old = (ofs_u32)(rd64(d + 0x30) / rs);
    size = (ofs_u64)(old + MFT_GROW) * rs;
    if (cb > rs) size = (size + cb - 1) / cb * cb;
    nrec = (ofs_u32)(size / rs);
    bytes = (nrec + 63) / 64 * 8;
    if (!bm[8]) {
        len = rd32(bm + 0x10);
        if (bytes > len) {
            if ((rc = attr_resize(v, b, bm, (rd16(bm + 0x14) + bytes + 7) & ~7UL))) goto spoilt;
            val = bm + rd16(bm + 0x14);
            memset(val + len, 0, bytes - len);
            wr32(bm + 0x10, bytes);
        }
    } else if (bytes > rd64(bm + 0x30) && (rc = nr_grow(v, b, bm, bytes, 1))) {
        goto spoilt;
    }
    d = (ofs_u8 *)find_attr(v, b, AT_DATA, 0);
    if ((rc = nr_grow(v, b, d, size, 0))) goto spoilt;
    if ((rc = mft_runs(v, d))) goto spoilt;
    v->rec_no = NONE;                           /* the new records, through rec */
    for (i = old; i < nrec; ++i) {
        memset(r, 0, rs);
        memcpy(r, "FILE", 4);
        wr16(r + 4, rd16(b + 4)); wr16(r + 6, rd16(b + 6));
        first = (rd16(b + 4) + 2u * rd16(b + 6) + 7) & ~7u;
        wr16(r + 0x14, (ofs_u16)first);
        wr32(r + 0x18, first + 8);
        wr32(r + 0x1C, rs);
        if (rd16(b + 4) >= 0x30) wr32(r + 0x2C, i);
        wr32(r + first, AT_END);
        if ((rc = write_rec(v, i, r))) return rc;
    }
    return write_rec(v, 0, b);
spoilt:
    v->rec2_no = NONE;
    if (!load_rec(v, 0, b, &v->rec2_no) && (d = (ofs_u8 *)find_attr(v, b, AT_DATA, 0))) mft_runs(v, d);
    return rc;
}

/* a free MFT record, marked in use in $MFT's $BITMAP: *no */
static int mft_alloc(struct ofs_ntfs *v, ofs_u32 *no)
{
    const ofs_u8 *d, *bm, *val, *s;
    ofs_u32 bits, i, len, blk;
    ofs_lba lba;
    int rc, pass;
    for (pass = 0; pass < 2; ++pass) {
        if ((rc = load_rec(v, 0, v->rec2, &v->rec2_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
        if (!(d = find_attr(v, v->rec2, AT_DATA, 0)) || !d[8] || !(bm = find_attr(v, v->rec2, AT_BITMAP, 0)))
            return OFS_NTFS_ENOSPACE;
        bits = (ofs_u32)(rd64(d + 0x30) / v->rec_size);
        if (!bm[8]) {
            if (!(val = res_value(bm, &len))) return OFS_NTFS_EBAD;
            if (len * 8 < bits) bits = len * 8;
            for (i = MFT_FIRST; i < bits; ++i)
                if (!(val[i >> 3] >> (i & 7) & 1)) { *no = i; return mft_bit(v, i, 1); }
        } else {
            if (rd64(bm + 0x38) * 8 < bits) bits = (ofs_u32)rd64(bm + 0x38) * 8;
            for (i = MFT_FIRST; i < bits;) {
                blk = i >> 12;
                if ((rc = attr_sector(v, bm, blk, &lba))) return rc;
                if (lba == NOBUF) return OFS_NTFS_EBAD;
                if (!(s = sector(v, lba))) return OFS_NTFS_EIO;
                for (; i < bits && i >> 12 == blk; ++i)
                    if (!(s[i >> 3 & 511] >> (i & 7) & 1)) { *no = i; return mft_bit(v, i, 1); }
            }
        }
        if (pass) break;
        if ((rc = mft_grow(v))) return rc;
    }
    return OFS_NTFS_EBAD;
}

/* record no (the bit already set) made: $STANDARD_INFORMATION, the
   $FILE_NAME key (klen bytes), then $DATA (empty) or $INDEX_ROOT (empty,
   its first 16 bytes from iroot); *seq its sequence number */
static int rec_make(struct ofs_ntfs *v, ofs_u32 no, int is_dir, const ofs_u8 *key, ofs_u32 klen,
                    const ofs_u8 *iroot, ofs_u32 secid, ofs_u64 t, ofs_u16 *seq)
{
    ofs_u8 *b = v->rec2, *a, *val;
    unsigned n = v->rec_size / 512, i, usa, cnt;
    ofs_u32 p, len;
    ofs_lba lba;
    int rc, ok;
    v->rec2_no = NONE;
    for (i = 0; i < n; ++i) {
        if ((rc = mft_sector(v, no * n + i, &lba))) return rc;
        if (blk_read(v, lba, b + i * 512)) return OFS_NTFS_EIO;
    }
    ok = !memcmp(b, "FILE", 4) && !fixup(b, v->rec_size);
    if (ok && (rd16(b + 0x16) & 1)) return OFS_NTFS_EBAD;  /* free by the bitmap, but in use */
    *seq = ok ? rd16(b + 0x10) : 0;
    if (!*seq) *seq = 1;
    usa = ok ? rd16(b + 4) : (v->ver_minor ? 0x30u : 0x2Au);
    cnt = n + 1;
    memset(b, 0, v->rec_size);
    memcpy(b, "FILE", 4);
    wr16(b + 4, (ofs_u16)usa); wr16(b + 6, (ofs_u16)cnt);
    wr16(b + 0x10, *seq);
    wr16(b + 0x12, 1);                          /* links */
    wr16(b + 0x16, (ofs_u16)(is_dir ? 3 : 1));
    wr32(b + 0x1C, v->rec_size);
    if (usa >= 0x30) wr32(b + 0x2C, no);
    p = (usa + 2 * cnt + 7) & ~7u;
    wr16(b + 0x14, (ofs_u16)p);
    a = b + p;                                  /* $STANDARD_INFORMATION */
    wr32(a, AT_STD); wr32(a + 4, 0x60); wr32(a + 0x10, 0x48); wr16(a + 0x14, 0x18);
    val = a + 0x18;
    for (i = 0; i < 4; ++i) wr64(val + 8 * i, t);
    wr32(val + 0x20, is_dir ? 0 : OFS_NTFS_ARCH);
    wr32(val + 0x34, secid);
    p += 0x60;
    a = b + p;                                  /* $FILE_NAME */
    len = (0x18 + klen + 7) & ~7UL;
    wr32(a, AT_FNAME); wr32(a + 4, len); wr16(a + 0x0E, 1);
    wr32(a + 0x10, klen); wr16(a + 0x14, 0x18); a[0x16] = 1;   /* indexed */
    memcpy(a + 0x18, key, klen);
    p += len;
    a = b + p;
    if (!is_dir) {                              /* $DATA */
        wr32(a, AT_DATA); wr32(a + 4, 0x18); wr16(a + 0x0E, 2); wr16(a + 0x14, 0x18);
        p += 0x18;
    } else {                                    /* $INDEX_ROOT $I30 */
        wr32(a, AT_IROOT); wr32(a + 4, 0x50); a[9] = 4; wr16(a + 0x0A, 0x18); wr16(a + 0x0E, 2);
        wr32(a + 0x10, 0x30); wr16(a + 0x14, 0x20);
        memcpy(a + 0x18, i30, 8);
        val = a + 0x20;
        memcpy(val, iroot, 16);
        wr32(val + 0x10, 0x10); wr32(val + 0x14, 0x20); wr32(val + 0x18, 0x20);
        wr16(val + 0x20 + 8, 16); wr16(val + 0x20 + 12, 2);    /* the last entry */
        p += 0x50;
    }
    wr32(b + p, AT_END);
    wr32(b + 0x18, p + 8);
    wr16(b + 0x28, 3);                          /* the next attribute id */
    return write_rec(v, no, b);
}

/* record no free again (its bit off, not in use, the next sequence number) */
static int mft_free(struct ofs_ntfs *v, ofs_u32 no)
{
    ofs_u16 seq;
    int rc;
    if ((rc = load_rec(v, no, v->rec2, &v->rec2_no))) return rc == OFS_NTFS_END ? mft_bit(v, no, 0) : rc;
    wr16(v->rec2 + 0x16, (ofs_u16)(rd16(v->rec2 + 0x16) & ~1u));
    seq = (ofs_u16)(rd16(v->rec2 + 0x10) + 1);
    wr16(v->rec2 + 0x10, seq ? seq : 1);
    if ((rc = write_rec(v, no, v->rec2))) return rc;
    v->rec2_no = NONE;
    return mft_bit(v, no, 0);
}

/* the index node k of directory dir: NONE the root (in rec), else block k
   (in idx); *base its index header, *limit the bytes it may hold, *ra the
   root's attribute */
static int node_get(struct ofs_ntfs *v, ofs_u32 dir, ofs_u32 k, ofs_u8 **base, ofs_u32 *limit, ofs_u8 **ra)
{
    const ofs_u8 *a, *val;
    ofs_u32 len;
    int rc;
    if (k == NONE) {
        if ((rc = ext_attr(v, dir, AT_IROOT, 1, 0, v->rec, &v->rec_no, &a)))
            return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
        if (v->rec_no != dir) return OFS_NTFS_ENOSPACE;   /* in an extension record */
        if (!(val = res_value(a, &len)) || len < 32) return OFS_NTFS_EBAD;
        *base = (ofs_u8 *)val + 16; *limit = len - 16; *ra = (ofs_u8 *)a;
    } else {
        rc = load_idx(v, dir, k);
        if (rc == UNUSED || rc == OFS_NTFS_END) return OFS_NTFS_EBAD;
        if (rc) return rc;
        *base = v->idx + 24; *limit = v->idx_size - 24u; *ra = 0;
    }
    if (rd32(*base) < 16 || rd32(*base) > rd32(*base + 4) || rd32(*base + 4) > *limit) return OFS_NTFS_EBAD;
    return OFS_NTFS_OK;
}

/* where key goes in the node at base: *at the entry it goes before, *sub
   that entry's child (NOSUB: a leaf); EEXIST when exist and the name is
   there (case-insensitively) */
static int node_find(struct ofs_ntfs *v, const ofs_u8 *base, const ofs_u8 *key, int exist, ofs_u32 *at, ofs_u64 *sub)
{
    ofs_u32 used = rd32(base + 4), off, elen, klen, fl;
    const ofs_u8 *p;
    int r, ic, rc;
    for (off = rd32(base);; off += elen) {
        if (off + 16 > used) return OFS_NTFS_EBAD;
        p = base + off;
        elen = rd16(p + 8); klen = rd16(p + 10); fl = rd16(p + 12);
        if (elen < 16 || (elen & 7) || off + elen > used || ((fl & 1) && elen < 24)) return OFS_NTFS_EBAD;
        if (!(fl & 2)) {
            if (klen < 0x42 || 16 + klen + ((fl & 1) ? 8 : 0) > elen || 0x42u + 2u * p[16 + 0x40] > klen)
                return OFS_NTFS_EBAD;
            if ((rc = fn_cmp(v, key, p + 16, &r, &ic))) return rc;
            if (ic && exist) return OFS_NTFS_EEXIST;
            if (r > 0) continue;
        }
        *at = off;
        *sub = (fl & 1) ? rd64(p + elen - 8) : NOSUB;
        return OFS_NTFS_OK;
    }
}

/* the entry in ent into node k of dir, where its key goes; ENOSPACE when
   the node has no room; *pos (pos not 0) where it went */
static int node_put(struct ofs_ntfs *v, ofs_u32 dir, ofs_u32 k, ofs_u32 *pos)
{
    ofs_u8 *base, *ra;
    ofs_u32 limit, at, used, esize = rd16(v->ent + 8);
    ofs_u64 sub;
    int rc;
    if ((rc = node_get(v, dir, k, &base, &limit, &ra))) return rc;
    if ((rc = node_find(v, base, v->ent + 16, 0, &at, &sub))) return rc;
    used = rd32(base + 4);
    if (k == NONE) {
        if ((rc = attr_resize(v, v->rec, ra, rd32(ra + 4) + esize))) return rc;
        memmove(base + at + esize, base + at, used - at);
        memcpy(base + at, v->ent, esize);
        wr32(ra + 0x10, rd32(ra + 0x10) + esize);
        wr32(base + 4, used + esize);
        wr32(base + 8, rd32(base + 8) + esize);
        rc = write_rec(v, dir, v->rec);
    } else {
        if (rd32(base + 8) > limit) return OFS_NTFS_EBAD;
        if (used + esize > rd32(base + 8)) return OFS_NTFS_ENOSPACE;
        memmove(base + at + esize, base + at, used - at);
        memcpy(base + at, v->ent, esize);
        wr32(base + 4, used + esize);
        rc = write_idx(v);
    }
    if (!rc && pos) *pos = (k == NONE ? 0 : k + 1) << 16 | at;
    return rc;
}

/* a free index block in the directory record b (in memory; not written):
   *k and its blocks (512 bytes) in lbas; $INDEX_ALLOCATION and $BITMAP
   made when the directory has none, the allocation grown when no block is
   free (runs in idx) */
static int idx_alloc_in(struct ofs_ntfs *v, ofs_u8 *b, ofs_u32 *k, ofs_lba *lbas)
{
    ofs_u8 *ia, *bm, *val;
    ofs_u32 len, blocks, nb, i, s;
    int rc;
    ia = (ofs_u8 *)find_attr(v, b, AT_IALLOC, 1);
    bm = (ofs_u8 *)find_attr(v, b, AT_BITMAP, 1);
    if (!ia != !bm) return OFS_NTFS_ENOSPACE;   /* one of them in an extension record */
    if (!ia) {
        if (find_attr(v, b, AT_LIST, 0)) return OFS_NTFS_ENOSPACE;
        if ((rc = attr_insert(v, b, AT_IALLOC, 0x50, &ia))) return rc;
        ia[8] = 1; ia[9] = 4; wr16(ia + 0x0A, 0x40); wr16(ia + 0x20, 0x48);
        wr64(ia + 0x18, ~(ofs_u64)0);           /* no clusters yet */
        memcpy(ia + 0x40, i30, 8);
        if ((rc = attr_insert(v, b, AT_BITMAP, 0x28, &bm))) return rc;
        bm[9] = 4; wr16(bm + 0x0A, 0x18); wr32(bm + 0x10, 8); wr16(bm + 0x14, 0x20);
        memcpy(bm + 0x18, i30, 8);
        ia = (ofs_u8 *)find_attr(v, b, AT_IALLOC, 1);
    }
    if (bm[8] || !ia[8]) return OFS_NTFS_ENOSPACE;   /* a non-resident $BITMAP: not yet */
    blocks = (ofs_u32)(rd64(ia + 0x30) / v->idx_size);
    val = bm + rd16(bm + 0x14);
    len = rd32(bm + 0x10);
    nb = len * 8;
    for (i = 0; i < blocks && i < nb && (val[i >> 3] >> (i & 7) & 1); ++i) ;
    if (i >= nb) {                              /* the bitmap grows by 8 bytes */
        if ((rc = attr_resize(v, b, bm, (rd16(bm + 0x14) + len + 8 + 7) & ~7UL))) return rc;
        memset(bm + rd16(bm + 0x14) + len, 0, 8);
        wr32(bm + 0x10, len + 8);
    }
    if (i >= blocks) {                          /* a new block at the end */
        ia = (ofs_u8 *)find_attr(v, b, AT_IALLOC, 1);
        if ((rc = nr_grow(v, b, ia, (ofs_u64)(i + 1) * v->idx_size, 0))) return rc;
    }
    bm = (ofs_u8 *)find_attr(v, b, AT_BITMAP, 1);
    val = bm + rd16(bm + 0x14);
    val[i >> 3] |= (ofs_u8)(1u << (i & 7));
    ia = (ofs_u8 *)find_attr(v, b, AT_IALLOC, 1);
    for (s = 0; s < v->idx_size / 512u; ++s) {
        if ((rc = attr_sector(v, ia, (ofs_u32)((ofs_u64)i * v->idx_size >> 9) + s, &lbas[s]))) return rc;
        if (lbas[s] == NOBUF) return OFS_NTFS_EBAD;
    }
    *k = i;
    return OFS_NTFS_OK;
}

/* the same, the record of dir through rec2, written */
static int idx_alloc(struct ofs_ntfs *v, ofs_u32 dir, ofs_u32 *k, ofs_lba *lbas)
{
    int rc;
    if ((rc = load_rec(v, dir, v->rec2, &v->rec2_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    if ((rc = idx_alloc_in(v, v->rec2, k, lbas))) { v->rec2_no = NONE; return rc; }
    return write_rec(v, dir, v->rec2);
}

/* the root of dir (full) moves into a new index block *k; the root keeps
   its last entry only, pointing there.  The record is full, so the block
   is made in it after the root shrank: the block's image in rec2 first,
   then the root cut, the block allocated in the record, the block written,
   then the record */
static int root_down(struct ofs_ntfs *v, ofs_u32 dir, ofs_u32 *k)
{
    ofs_lba lbas[OFS_NTFS_MAXREC / 512];
    ofs_u8 *base, *ra, *h = v->rec2, *p;
    ofs_u32 limit, first, used, bfirst, cnt, vlen;
    int rc;
    if ((rc = node_get(v, dir, NONE, &base, &limit, &ra))) return rc;
    first = rd32(base); used = rd32(base + 4);
    v->rec2_no = NONE;                          /* the block's image */
    memset(h, 0, v->idx_size);
    memcpy(h, "INDX", 4);
    cnt = v->idx_size / 512u + 1;
    wr16(h + 4, 0x28); wr16(h + 6, (ofs_u16)cnt);
    bfirst = ((0x28 + 2 * cnt + 7) & ~7UL) - 0x18;
    if (bfirst + used - first > v->idx_size - 0x18u) return OFS_NTFS_EBAD;
    memcpy(h + 0x18 + bfirst, base + first, used - first);
    wr32(h + 0x18, bfirst);
    wr32(h + 0x1C, bfirst + used - first);
    wr32(h + 0x20, v->idx_size - 0x18u);
    h[0x24] = (ofs_u8)(base[12] & 1);
    p = base + first;                           /* the root: its last entry, to the block */
    memset(p, 0, 24);
    wr16(p + 8, 24); wr16(p + 12, 3);
    wr32(base + 4, first + 24); wr32(base + 8, first + 24);
    base[12] |= 1;
    vlen = 16 + first + 24;
    wr32(ra + 0x10, vlen);
    if ((rc = attr_resize(v, v->rec, ra, (rd16(ra + 0x14) + vlen + 7) & ~7UL)) ||
        (rc = idx_alloc_in(v, v->rec, k, lbas))) {
        v->rec_no = NONE;                       /* spoilt: read again */
        return rc;
    }
    ra = (ofs_u8 *)find_attr(v, v->rec, AT_IROOT, 1);
    wr64(ra + rd16(ra + 0x14) + 16 + first + 16, vcn_of(v, *k));
    wr64(h + 0x10, vcn_of(v, *k));
    memcpy(v->idx, h, v->idx_size);
    memcpy(v->idx_lba, lbas, sizeof(lbas));
    v->idx_dir = dir; v->idx_no = *k;
    if ((rc = write_idx(v))) return rc;
    return write_rec(v, dir, v->rec);
}

/* block k of dir (full) split at its middle entry: the entries before it
   into a new block, those after it stay; the entry in ent goes into its
   half (*pos where), then ent holds the middle entry with the new block
   as its child, for the node above */
static int node_split(struct ofs_ntfs *v, ofs_u32 dir, ofs_u32 k, ofs_u32 *pos)
{
    ofs_lba lbas[OFS_NTFS_MAXREC / 512];
    ofs_u8 *base, *ra, *p;
    ofs_u32 kl, limit, first, used, off, elen, moff = 0, mlen = 0, n, m, endlen;
    int rc, inner, r, ic;
    if ((rc = idx_alloc(v, dir, &kl, lbas))) return rc;
    if ((rc = node_get(v, dir, k, &base, &limit, &ra))) return rc;
    first = rd32(base); used = rd32(base + 4);
    inner = base[12] & 1;
    for (n = 0, off = first; off + 16 <= used && !(rd16(base + off + 12) & 2); off += elen, ++n) {
        elen = rd16(base + off + 8);
        if (elen < 16 || off + elen > used) return OFS_NTFS_EBAD;
    }
    if (n < 3) return OFS_NTFS_EBAD;
    /* the middle: the entry across half of the bytes, not the first nor the last */
    for (m = 0, off = first; m < n; off += elen, ++m) {
        elen = rd16(base + off + 8);
        if ((m >= 1 && off + elen > first + (used - first) / 2) || m == n - 2) { moff = off; mlen = elen; break; }
    }
    if (mlen > ENTMAX) return OFS_NTFS_EBAD;
    memcpy(v->ment, base + moff, mlen);
    /* the lower half, into the new block */
    endlen = inner ? 24 : 16;
    p = base + moff;
    memset(p, 0, used - moff);
    wr16(p + 8, (ofs_u16)endlen);
    wr16(p + 12, (ofs_u16)(inner ? 3 : 2));
    if (inner) wr64(p + 16, rd64(v->ment + mlen - 8));
    wr32(base + 4, moff + endlen);
    wr64(v->idx + 0x10, vcn_of(v, kl));
    memcpy(v->idx_lba, lbas, sizeof(lbas));
    v->idx_no = kl;
    if ((rc = write_idx(v))) return rc;
    /* the upper half stays in k */
    v->idx_no = NONE;
    if ((rc = node_get(v, dir, k, &base, &limit, &ra))) return rc;
    if (rd32(base + 4) != used) return OFS_NTFS_EBAD;
    memmove(base + first, base + moff + mlen, used - moff - mlen);
    memset(base + used - (moff + mlen - first), 0, moff + mlen - first);
    wr32(base + 4, used - (moff + mlen - first));
    if ((rc = write_idx(v))) return rc;
    /* the entry into its half */
    if ((rc = fn_cmp(v, v->ent + 16, v->ment + 16, &r, &ic))) return rc;
    rc = node_put(v, dir, r < 0 ? kl : k, pos);
    if (rc) return rc == OFS_NTFS_ENOSPACE ? OFS_NTFS_EBAD : rc;
    /* the middle entry, with the new block as its child, for the node above */
    if (!inner) {
        mlen += 8;
        wr16(v->ment + 8, (ofs_u16)mlen);
        wr16(v->ment + 12, (ofs_u16)(rd16(v->ment + 12) | 1));
    }
    wr64(v->ment + mlen - 8, vcn_of(v, kl));
    memcpy(v->ent, v->ment, mlen);
    return OFS_NTFS_OK;
}

/* the entry in ent into the index of dir; *pos where it went */
static int idx_insert(struct ofs_ntfs *v, ofs_u32 dir, ofs_u32 *pos)
{
    ofs_u32 path[DEPTH], node = NONE, at, limit;
    ofs_u8 *base, *ra;
    ofs_u64 sub;
    unsigned depth = 0;
    int rc, mine = 1;
    for (;;) {                                  /* down to the leaf */
        if ((rc = node_get(v, dir, node, &base, &limit, &ra))) return rc;
        if ((rc = node_find(v, base, v->ent + 16, 1, &at, &sub))) return rc;
        if (sub == NOSUB) break;
        if (depth == DEPTH) return OFS_NTFS_EBAD;
        path[depth++] = node;
        node = blk_of(v, sub);
    }
    for (;;) {                                  /* and up while nodes are full */
        rc = node_put(v, dir, node, mine ? pos : 0);
        if (rc != OFS_NTFS_ENOSPACE) return rc;
        if (node == NONE) {
            if ((rc = root_down(v, dir, &node))) return rc;
            path[0] = NONE; depth = 1;
            continue;
        }
        if ((rc = node_split(v, dir, node, mine ? pos : 0))) return rc;
        mine = 0;
        if (!depth) return OFS_NTFS_EBAD;
        node = path[--depth];
    }
}

int ofs_ntfs_create(struct ofs_ntfs *v, struct ofs_ntfs_file *dir, const ofs_u16 *name, unsigned len, int is_dir,
                    ofs_u16 time, ofs_u16 date, ofs_u32 *pos)
{
    ofs_u8 *k = v->ent + 16, iroot[16];
    const ofs_u8 *a, *val;
    ofs_u32 klen, no, secid = 0, vlen, i;
    ofs_u16 pseq, seq;
    ofs_u64 t;
    int ns, rc;
    if (!v->write) return OFS_NTFS_EROFS;
    if (!v->bm_nruns || !v->up_nruns || v->idx_size < 2048) return OFS_NTFS_ENOSPACE;
    if ((ns = name_ns(name, len)) < 0) return OFS_NTFS_ENAME;
    if ((rc = load_rec(v, dir->first, v->rec2, &v->rec2_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    if (!(rd16(v->rec2 + 0x16) & 2)) return OFS_NTFS_EBAD;
    pseq = rd16(v->rec2 + 0x10);
    if ((a = find_attr(v, v->rec2, AT_STD, 0)) && (val = res_value(a, &vlen)) && vlen >= 0x38) secid = rd32(val + 0x34);
    if (!(a = find_attr(v, v->rec2, AT_IROOT, 1)) || !(val = res_value(a, &vlen)) || vlen < 16)
        return OFS_NTFS_ENOSPACE;
    memcpy(iroot, val, 16);
    /* the entry: its key, the $FILE_NAME */
    t = nt_time(time, date, v->tz);
    memset(v->ent, 0, ENTMAX);
    klen = 0x42 + 2 * len;
    wr32(k, dir->first); wr16(k + 6, pseq);
    for (i = 0; i < 4; ++i) wr64(k + 8 + 8 * i, t);
    wr32(k + 0x38, is_dir ? F_DIR : OFS_NTFS_ARCH);
    k[0x40] = (ofs_u8)len; k[0x41] = (ofs_u8)ns;
    for (i = 0; i < len; ++i) wr16(k + 0x42 + 2 * i, name[i]);
    wr16(v->ent + 8, (ofs_u16)(16 + ((klen + 7) & ~7UL)));
    wr16(v->ent + 10, (ofs_u16)klen);
    if ((rc = log_reset(v))) return rc;
    if ((rc = mft_alloc(v, &no))) return rc;
    if ((rc = rec_make(v, no, is_dir, k, klen, iroot, secid, t, &seq))) { mft_bit(v, no, 0); return rc; }
    wr32(v->ent, no); wr16(v->ent + 6, seq);
    if ((rc = idx_insert(v, dir->first, pos))) { mft_free(v, no); return rc; }
    return finish(v, dir, time, date, 0);
}
/* attribute a out of record b */
static void attr_remove(ofs_u8 *b, ofs_u8 *a)
{
    ofs_u32 used = rd32(b + 0x18), olen = rd32(a + 4), at = (ofs_u32)(a - b);
    memmove(a, a + olen, used - at - olen);
    memset(b + used - olen, 0, olen);
    wr32(b + 0x18, used - olen);
}

/* ---- removing and renaming (stage 2c) ---- */

static ofs_u8 held[ENTMAX];             /* an entry kept across index changes */
static ofs_u8 renamed[ENTMAX];          /* the entry a rename puts in */

/* the entry at off out of node k of dir; the node is not emptied of its
   last entry (the caller sees to an empty leaf) */
static int node_cut(struct ofs_ntfs *v, ofs_u32 dir, ofs_u32 k, ofs_u32 off)
{
    ofs_u8 *base, *ra;
    ofs_u32 limit, used, elen;
    int rc;
    if ((rc = node_get(v, dir, k, &base, &limit, &ra))) return rc;
    used = rd32(base + 4);
    if (off + 16 > used) return OFS_NTFS_EBAD;
    elen = rd16(base + off + 8);
    if (elen < 16 || off + elen > used || (rd16(base + off + 12) & 2)) return OFS_NTFS_EBAD;
    memmove(base + off, base + off + elen, used - off - elen);
    memset(base + used - elen, 0, elen);
    wr32(base + 4, used - elen);
    if (k != NONE) return write_idx(v);
    wr32(base + 8, rd32(base + 8) - elen);
    wr32(ra + 0x10, rd32(ra + 0x10) - elen);
    if ((rc = attr_resize(v, v->rec, ra, rd32(ra + 4) - elen))) return rc;
    return write_rec(v, dir, v->rec);
}

/* the last entry of node k (*at) and its child (NOSUB: none); *prev the
   real entry before it (NONE: none) */
static int node_last(struct ofs_ntfs *v, ofs_u32 dir, ofs_u32 k, ofs_u8 **pbase, ofs_u32 *at, ofs_u32 *prev,
                     ofs_u64 *sub)
{
    ofs_u8 *base, *ra, *p;
    ofs_u32 limit, used, off, elen, fl;
    int rc;
    if ((rc = node_get(v, dir, k, &base, &limit, &ra))) return rc;
    used = rd32(base + 4);
    *prev = NONE;
    for (off = rd32(base);; off += elen) {
        if (off + 16 > used) return OFS_NTFS_EBAD;
        p = base + off;
        elen = rd16(p + 8); fl = rd16(p + 12);
        if (elen < 16 || off + elen > used || ((fl & 1) && elen < 24)) return OFS_NTFS_EBAD;
        if (fl & 2) break;
        *prev = off;
    }
    *at = off;
    *sub = (fl & 1) ? rd64(p + elen - 8) : NOSUB;
    *pbase = base;
    return OFS_NTFS_OK;
}

/* the entry of record no with key into node k of dir: *at, *sub its
   child; *hit 0: not here, *at the entry whose child to go down */
static int node_seek(struct ofs_ntfs *v, ofs_u32 dir, ofs_u32 k, const ofs_u8 *key, ofs_u32 no, ofs_u32 *at,
                     ofs_u64 *sub, int *hit)
{
    ofs_u8 *base, *ra, *p;
    ofs_u32 limit, used, off, elen, klen, fl;
    int r, ic, rc;
    if ((rc = node_get(v, dir, k, &base, &limit, &ra))) return rc;
    used = rd32(base + 4);
    for (off = rd32(base);; off += elen) {
        if (off + 16 > used) return OFS_NTFS_EBAD;
        p = base + off;
        elen = rd16(p + 8); klen = rd16(p + 10); fl = rd16(p + 12);
        if (elen < 16 || (elen & 7) || off + elen > used || ((fl & 1) && elen < 24)) return OFS_NTFS_EBAD;
        *hit = 0;
        if (!(fl & 2)) {
            if (klen < 0x42 || 16 + klen + ((fl & 1) ? 8 : 0) > elen || 0x42u + 2u * p[16 + 0x40] > klen)
                return OFS_NTFS_EBAD;
            if ((rc = fn_cmp(v, key, p + 16, &r, &ic))) return rc;
            *hit = !r && rd32(p) == no && !rd16(p + 4);
            if (r > 0 || (!r && !*hit)) continue;
        }
        *at = off;
        *sub = (fl & 1) ? rd64(p + elen - 8) : NOSUB;
        return OFS_NTFS_OK;
    }
}

/* down from the root to the entry of no with key: path[] the nodes above
   (*depth), *node and *at where it is */
static int idx_seek(struct ofs_ntfs *v, ofs_u32 dir, const ofs_u8 *key, ofs_u32 no, ofs_u32 *path, unsigned *depth,
                    ofs_u32 *node, ofs_u32 *at)
{
    ofs_u64 sub;
    int rc, hit;
    *node = NONE; *depth = 0;
    for (;;) {
        if ((rc = node_seek(v, dir, *node, key, no, at, &sub, &hit))) return rc;
        if (hit) return OFS_NTFS_OK;
        if (sub == NOSUB || *depth == DEPTH) return OFS_NTFS_EBAD;   /* the record's name not in the index */
        path[(*depth)++] = *node;
        *node = blk_of(v, sub);
    }
}

/* ent into node of dir and up while nodes are full (path[] above it) */
static int idx_up(struct ofs_ntfs *v, ofs_u32 dir, ofs_u32 *path, unsigned depth, ofs_u32 node, ofs_u32 *pos)
{
    int rc, mine = 1;
    for (;;) {
        rc = node_put(v, dir, node, mine ? pos : 0);
        if (rc != OFS_NTFS_ENOSPACE) return rc;
        if (node == NONE) {
            if ((rc = root_down(v, dir, &node))) return rc;
            path[0] = NONE; depth = 1;
            continue;
        }
        if ((rc = node_split(v, dir, node, mine ? pos : 0))) return rc;
        mine = 0;
        if (!depth) return OFS_NTFS_EBAD;
        node = path[--depth];
    }
}

/* index block k of dir free in its $BITMAP */
static int idx_free(struct ofs_ntfs *v, ofs_u32 dir, ofs_u32 k)
{
    ofs_u8 *bm, *val;
    ofs_u32 len;
    int rc;
    if ((rc = load_rec(v, dir, v->rec2, &v->rec2_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    if (!(bm = (ofs_u8 *)find_attr(v, v->rec2, AT_BITMAP, 1)) || bm[8]) return OFS_NTFS_ENOSPACE;
    if (!(val = (ofs_u8 *)res_value(bm, &len)) || k / 8 >= len) return OFS_NTFS_EBAD;
    val[k >> 3] &= (ofs_u8)~(1u << (k & 7));
    if (v->idx_dir == dir && v->idx_no == k) v->idx_no = NONE;
    return write_rec(v, dir, v->rec2);
}

/* the last entry of node k (a 24-byte one, with a child) becomes a leaf's
   (16 bytes, none): the node a leaf */
static int node_leaf(struct ofs_ntfs *v, ofs_u32 dir, ofs_u32 k)
{
    ofs_u8 *base, *ra, *p;
    ofs_u32 limit, at, prev, used;
    ofs_u64 sub;
    int rc;
    if ((rc = node_last(v, dir, k, &base, &at, &prev, &sub))) return rc;
    if (sub == NOSUB) return OFS_NTFS_OK;
    if ((rc = node_get(v, dir, k, &base, &limit, &ra))) return rc;
    p = base + at;
    used = rd32(base + 4);
    memset(p + 16, 0, 8);
    wr16(p + 8, 16); wr16(p + 12, 2);
    wr32(base + 4, used - 8);
    base[12] &= (ofs_u8)~1u;
    if (k != NONE) return write_idx(v);
    wr32(base + 8, rd32(base + 8) - 8);
    wr32(ra + 0x10, rd32(ra + 0x10) - 8);
    if ((rc = attr_resize(v, v->rec, ra, rd32(ra + 4) - 8))) return rc;
    return write_rec(v, dir, v->rec);
}

/* the leaf l of dir is empty (path[] above it): it goes, and the entry of
   its parent that led there is put in again from the top (an empty parent
   in turn goes too, up to the root, which becomes a leaf) */
static int leaf_gone(struct ofs_ntfs *v, ofs_u32 dir, ofs_u32 *path, unsigned depth, ofs_u32 l)
{
    ofs_u8 *base, *ra, *p;
    ofs_u32 par, limit, used, off, elen, fl, len;
    ofs_u64 vcn;
    int rc;
    for (;;) {
        if (l == NONE) return OFS_NTFS_OK;          /* the root may be empty */
        if (!depth) return OFS_NTFS_EBAD;
        par = path[depth - 1];
        vcn = vcn_of(v, l);
        if ((rc = idx_free(v, dir, l))) return rc;
        if ((rc = node_get(v, dir, par, &base, &limit, &ra))) return rc;
        used = rd32(base + 4);
        for (off = rd32(base);; off += elen) {      /* the entry leading to l */
            if (off + 16 > used) return OFS_NTFS_EBAD;
            p = base + off;
            elen = rd16(p + 8); fl = rd16(p + 12);
            if (elen < 24 || !(fl & 1) || off + elen > used) return OFS_NTFS_EBAD;
            if (rd64(p + elen - 8) == vcn) break;
            if (fl & 2) return OFS_NTFS_EBAD;
        }
        if (!(fl & 2)) {                            /* a real entry: out, and in again */
            len = elen - 8;
            memcpy(v->ent, p, len);
            wr16(v->ent + 8, (ofs_u16)len); wr16(v->ent + 12, (ofs_u16)(fl & ~1u));
            if ((rc = node_cut(v, dir, par, off))) return rc;
            return idx_insert(v, dir, 0);
        }
        if (off != rd32(base)) {                    /* the last: the entry before it leads there instead */
            ofs_u32 prev = rd32(base), pl;
            while (prev + rd16(base + prev + 8) < off) prev += rd16(base + prev + 8);
            p = base + prev;
            pl = rd16(p + 8);
            if (pl < 24 || !(rd16(p + 12) & 1)) return OFS_NTFS_EBAD;
            vcn = rd64(p + pl - 8);
            memcpy(v->ent, p, pl - 8);
            wr16(v->ent + 8, (ofs_u16)(pl - 8)); wr16(v->ent + 12, (ofs_u16)(rd16(p + 12) & ~1u));
            if ((rc = node_cut(v, dir, par, prev))) return rc;
            if ((rc = node_get(v, dir, par, &base, &limit, &ra))) return rc;
            p = base + prev;                        /* the last entry, moved up */
            if (!(rd16(p + 12) & 2)) return OFS_NTFS_EBAD;
            wr64(p + rd16(p + 8) - 8, vcn);
            if ((rc = par == NONE ? write_rec(v, dir, v->rec) : write_idx(v))) return rc;
            return idx_insert(v, dir, 0);
        }
        if ((rc = node_leaf(v, dir, par))) return rc;   /* nothing left in the parent */
        l = par; --depth;
    }
}

/* the entry of record no with key out of dir's index: a leaf's simply; an
   inner one's place taken by the last entry below it (its predecessor) */
static int idx_delete(struct ofs_ntfs *v, ofs_u32 dir, const ofs_u8 *key, ofs_u32 no)
{
    ofs_u32 path[DEPTH], epath[DEPTH], node, at, enode, eat, leaf, prev, plen, elen;
    ofs_u8 *base, *ra, *p;
    ofs_u32 limit;
    ofs_u64 sub, child;
    unsigned depth, edepth;
    int rc;
    if ((rc = idx_seek(v, dir, key, no, path, &depth, &node, &at))) return rc;
    if ((rc = node_get(v, dir, node, &base, &limit, &ra))) return rc;
    p = base + at;
    elen = rd16(p + 8);
    if (!(rd16(p + 12) & 1)) {                      /* in a leaf */
        if ((rc = node_cut(v, dir, node, at))) return rc;
        leaf = node;
    } else {
        child = rd64(p + elen - 8);
        enode = node; eat = at; edepth = depth;
        memcpy(epath, path, sizeof(path));
        if (depth == DEPTH) return OFS_NTFS_EBAD;
        path[depth++] = node;
        node = blk_of(v, child);
        for (;;) {                                  /* the last leaf below it */
            if ((rc = node_last(v, dir, node, &base, &at, &prev, &sub))) return rc;
            if (sub == NOSUB) break;
            if (depth == DEPTH) return OFS_NTFS_EBAD;
            path[depth++] = node;
            node = blk_of(v, sub);
        }
        if (prev == NONE) return OFS_NTFS_EBAD;   /* an empty leaf */
        leaf = node;
        plen = rd16(base + prev + 8);
        memcpy(v->ment, base + prev, plen);
        if ((rc = node_cut(v, dir, leaf, prev))) return rc;
        /* the predecessor in the entry's place, with its child */
        if ((rc = node_cut(v, dir, enode, eat))) return rc;
        if (plen + 8 > ENTMAX) return OFS_NTFS_EBAD;
        memcpy(v->ent, v->ment, plen);
        wr16(v->ent + 8, (ofs_u16)(plen + 8));
        wr16(v->ent + 12, (ofs_u16)(rd16(v->ent + 12) | 1));
        wr64(v->ent + plen, child);
        memcpy(held, v->ent, plen + 8);
        if ((rc = idx_up(v, dir, epath, edepth, enode, 0))) return rc;
        /* the way to the leaf again (a split may have moved it) */
        if ((rc = idx_seek(v, dir, held + 16, rd32(held), path, &depth, &node, &at))) return rc;
        if ((rc = node_get(v, dir, node, &base, &limit, &ra))) return rc;
        p = base + at;
        if (!(rd16(p + 12) & 1)) return OFS_NTFS_EBAD;
        if (depth == DEPTH) return OFS_NTFS_EBAD;
        path[depth++] = node;
        node = blk_of(v, rd64(p + rd16(p + 8) - 8));
        for (;;) {
            if ((rc = node_last(v, dir, node, &base, &at, &prev, &sub))) return rc;
            if (sub == NOSUB) break;
            if (depth == DEPTH) return OFS_NTFS_EBAD;
            path[depth++] = node;
            node = blk_of(v, sub);
        }
        leaf = node;
    }
    if (leaf == NONE) return OFS_NTFS_OK;
    if ((rc = node_last(v, dir, leaf, &base, &at, &prev, &sub))) return rc;
    return prev == NONE ? leaf_gone(v, dir, path, depth, leaf) : OFS_NTFS_OK;
}

static ofs_u8 keys[2][0x42 + 2 * 255];   /* a record's names: a Win32 and a DOS one */

/* the names of record no (base record b, in rec2): all in dir (else
   ENOSPACE: a hard link elsewhere, not yet), at most two; no attribute
   list */
static int names_of(struct ofs_ntfs *v, const ofs_u8 *b, ofs_u32 dir, unsigned *n)
{
    const ofs_u8 *a, *val;
    ofs_u32 alen, len;
    *n = 0;
    if (find_attr(v, b, AT_LIST, 0)) return OFS_NTFS_ENOSPACE;
    for (a = b + rd16(b + 0x14); a + 0x18 <= b + v->rec_size && rd32(a) != AT_END; a += alen) {
        alen = rd32(a + 4);
        if (alen < 0x18 || alen > (ofs_u32)(b + v->rec_size - a)) return OFS_NTFS_EBAD;
        if (rd32(a) != AT_FNAME) continue;
        if (!(val = res_value(a, &len)) || len < 0x42 || 0x42u + 2u * val[0x40] > len) return OFS_NTFS_EBAD;
        if (rd32(val) != dir || rd16(val + 4)) return OFS_NTFS_ENOSPACE;
        if (*n == 2) return OFS_NTFS_ENOSPACE;
        memcpy(keys[*n], val, 0x42 + 2u * val[0x40]);
        ++*n;
    }
    return *n ? OFS_NTFS_OK : OFS_NTFS_EBAD;
}

int ofs_ntfs_empty(struct ofs_ntfs *v, struct ofs_ntfs_file *dir)
{
    struct ofs_ntfs_ent e;
    ofs_u32 pos = 0;
    int rc = ofs_ntfs_dir_name(v, dir, &pos, &e);
    return rc == OFS_NTFS_END ? 1 : rc ? rc : 0;
}

/* the clusters of the non-resident attributes of record b free */
static int free_clusters(struct ofs_ntfs *v, const ofs_u8 *b)
{
    struct ofs_ntfs_run *rs = (struct ofs_ntfs_run *)v->idx;
    const ofs_u8 *a;
    ofs_u32 alen;
    unsigned n, i;
    int rc = OFS_NTFS_OK;
    v->idx_no = NONE;                           /* idx holds runs now */
    for (a = b + rd16(b + 0x14); !rc && a + 0x18 <= b + v->rec_size && rd32(a) != AT_END; a += alen) {
        alen = rd32(a + 4);
        if (alen < 0x18 || alen > (ofs_u32)(b + v->rec_size - a)) return OFS_NTFS_EBAD;
        if (!a[8]) continue;
        if (alen < 0x40 || rd32(a + 0x10)) return OFS_NTFS_EBAD;   /* the whole attribute here */
        if ((rc = runs_get(a, rs, &n))) break;
        for (i = 0; !rc && i < n; ++i)
            if (rs[i].lcn != NONE && rs[i].len) rc = bm_set(v, rs[i].lcn, rs[i].len, 0);
    }
    v->idx_no = NONE;
    return rc;
}

/* refused: a system file, one Windows keeps in an index of $Extend
   (object ID, reparse point), not in use */
static int plain(struct ofs_ntfs *v, const ofs_u8 *b, ofs_u32 no)
{
    if (no < 24 || !(rd16(b + 0x16) & 1) || rd32(b + 0x20) || rd16(b + 0x24)) return OFS_NTFS_EBAD;
    if (find_attr(v, b, 0x40, 0) || find_attr(v, b, 0xC0, 0)) return OFS_NTFS_ENOSPACE;
    return OFS_NTFS_OK;
}

int ofs_ntfs_remove(struct ofs_ntfs *v, struct ofs_ntfs_file *dir, ofs_u32 no, ofs_u16 time, ofs_u16 date)
{
    unsigned n, i;
    int rc;
    if (!v->write) return OFS_NTFS_EROFS;
    if (!v->bm_nruns || !v->up_nruns) return OFS_NTFS_ENOSPACE;
    if ((rc = load_rec(v, no, v->rec2, &v->rec2_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    if ((rc = plain(v, v->rec2, no)) || (rc = names_of(v, v->rec2, dir->first, &n))) return rc;
    if (rd16(v->rec2 + 0x16) & 2) {
        struct ofs_ntfs_file d;
        memset(&d, 0, sizeof(d));
        d.first = no;
        if ((rc = ofs_ntfs_empty(v, &d)) < 0) return rc;
        if (!rc) return OFS_NTFS_EEXIST;            /* not empty */
    }
    if ((rc = log_reset(v))) return rc;
    for (i = 0; i < n; ++i)                         /* the names first: a crash leaves a lost record */
        if ((rc = idx_delete(v, dir->first, keys[i], no))) return rc;
    if ((rc = load_rec(v, no, v->rec2, &v->rec2_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    if ((rc = free_clusters(v, v->rec2)) || (rc = mft_free(v, no))) return rc;
    return finish(v, dir, time, date, 0);
}

int ofs_ntfs_rename(struct ofs_ntfs *v, struct ofs_ntfs_file *dir, ofs_u32 no, struct ofs_ntfs_file *to,
                    const ofs_u16 *name, unsigned len, ofs_u16 time, ofs_u16 date, ofs_u32 *pos)
{
    ofs_u8 *b, *a, *k = v->ent + 16;
    const ofs_u8 *ca, *cv;
    ofs_u32 klen, alen, i, vl;
    ofs_u16 seq, tseq;
    unsigned n, w;
    int ns, rc;
    if (!v->write) return OFS_NTFS_EROFS;
    if (!v->bm_nruns || !v->up_nruns || v->idx_size < 2048) return OFS_NTFS_ENOSPACE;
    if ((ns = name_ns(name, len)) < 0) return OFS_NTFS_ENAME;
    if (no == to->first) return OFS_NTFS_EBAD;
    if ((rc = load_rec(v, to->first, v->rec2, &v->rec2_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    if (!(rd16(v->rec2 + 0x16) & 2)) return OFS_NTFS_EBAD;
    tseq = rd16(v->rec2 + 0x10);
    if ((rc = load_rec(v, no, v->rec2, &v->rec2_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    if ((rc = plain(v, v->rec2, no)) || (rc = names_of(v, v->rec2, dir->first, &n))) return rc;
    seq = rd16(v->rec2 + 0x10);
    w = n == 2 && keys[0][0x41] == 2 ? 1 : 0;      /* the Win32 (or POSIX) name, not the DOS one */
    /* the new key: the new parent and name; the times and flags of
       $STANDARD_INFORMATION and the sizes of $DATA, as Windows renames (the
       old $FILE_NAME's may be stale), the EA size kept */
    klen = 0x42 + 2 * len;
    memset(v->ent, 0, ENTMAX);
    memcpy(k, keys[w], 0x40);
    if ((ca = find_attr(v, v->rec2, AT_STD, 0)) && (cv = res_value(ca, &vl)) && vl >= 0x24) {
        memcpy(k + 8, cv, 32);
        wr32(k + 0x38, (rd32(k + 0x38) & F_DIR) | (rd32(cv + 0x20) & ~F_DIR));
    }
    if (!(rd16(v->rec2 + 0x16) & 2) && (ca = find_attr(v, v->rec2, AT_DATA, 0))) {
        wr64(k + 0x28, ca[8] ? rd64(ca + 0x28) : (rd32(ca + 0x10) + 7) & ~7UL);
        wr64(k + 0x30, ca[8] ? rd64(ca + 0x30) : rd32(ca + 0x10));
    }
    wr32(k, to->first); wr16(k + 4, 0); wr16(k + 6, tseq);
    k[0x40] = (ofs_u8)len; k[0x41] = (ofs_u8)ns;
    for (i = 0; i < len; ++i) wr16(k + 0x42 + 2 * i, name[i]);
    wr32(v->ent, no); wr16(v->ent + 6, seq);
    wr16(v->ent + 8, (ofs_u16)(16 + ((klen + 7) & ~7UL)));
    wr16(v->ent + 10, (ofs_u16)klen);
    memcpy(renamed, v->ent, ENTMAX);
    if ((rc = log_reset(v))) return rc;
    for (i = 0; i < n; ++i)
        if ((rc = idx_delete(v, dir->first, keys[i], no))) return rc;
    /* the record: its $FILE_NAMEs out, the new one in */
    if ((rc = load_rec(v, no, v->rec2, &v->rec2_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    b = v->rec2;
    while ((a = (ofs_u8 *)find_attr(v, b, AT_FNAME, 0))) attr_remove(b, a);
    alen = (0x18 + klen + 7) & ~7UL;
    if ((rc = attr_insert(v, b, AT_FNAME, alen, &a))) { v->rec2_no = NONE; return rc; }
    wr32(a + 0x10, klen); wr16(a + 0x14, 0x18); a[0x16] = 1;   /* indexed */
    memcpy(a + 0x18, renamed + 16, klen);
    wr16(b + 0x12, 1);                          /* one name now */
    if ((rc = write_rec(v, no, b))) return rc;
    memcpy(v->ent, renamed, ENTMAX);
    if ((rc = idx_insert(v, to->first, pos))) return rc;
    if ((rc = finish(v, dir, time, date, 0))) return rc;
    return to->first == dir->first ? OFS_NTFS_OK : finish(v, to, time, date, 0);
}

/* ---- extended attributes: setting (see above) ---- */

static ofs_u8 ean[OFS_NTFS_MAXREC];   /* the new $EA value */

int ofs_ntfs_ea_set(struct ofs_ntfs *v, struct ofs_ntfs_file *f, const char *name, const void OFS_FAR *val,
                    ofs_u16 vlen, int how, ofs_u16 time, ofs_u16 date)
{
    struct si_change c;
    ofs_u32 nl = (ofs_u32)strlen(name), off = 0, at, total = 0, packed = 0, need = 0, esz, used, room, i;
    ofs_u8 *b, *info, *ea, *p;
    int rc, found = 0;
    if (!v->write) return OFS_NTFS_EROFS;
    if (f->first < 16 && f->first != 5) return OFS_NTFS_EROFS;   /* system files, not the root */
    if (!nl || nl > 255) return OFS_NTFS_ENAME;
    if ((rc = ea_open(v, f->first))) return rc;
    if (ea_len && (ea_a[8] || v->rec2_no != f->first)) return OFS_NTFS_ENOSPACE;
    /* the new list: the others as they are, then this one */
    while (off < ea_len) {
        if ((rc = ea_next(v, &off, &at))) return rc;
        if (ea_same(name, eah + 8, eah[5])) { found = 1; continue; }
        esz = (8UL + eah[5] + 1 + rd16(eah + 6) + 3) & ~3UL;
        if (total + esz > sizeof(ean)) return OFS_NTFS_ENOSPACE;
        memset(ean + total, 0, esz);
        if ((rc = ea_get(v, at, ean + total, 8UL + eah[5] + 1 + rd16(eah + 6)))) return rc;
        wr32(ean + total, esz);
        packed += 5UL + eah[5] + rd16(eah + 6);
        if (eah[4] & 0x80) ++need;
        total += esz;
    }
    if (how == OFS_NTFS_EA_CREATE && found) return OFS_NTFS_EEXIST;
    if ((how == OFS_NTFS_EA_REPLACE || how == OFS_NTFS_EA_REMOVE) && !found) return OFS_NTFS_ENOATTR;
    if (how != OFS_NTFS_EA_REMOVE) {
        esz = (8UL + nl + 1 + vlen + 3) & ~3UL;
        packed += 5UL + nl + vlen;
        if (packed > 0xFFFFUL) return OFS_NTFS_EFULL;
        if (total + esz > sizeof(ean)) return OFS_NTFS_ENOSPACE;
        p = ean + total;
        memset(p, 0, esz);
        wr32(p, esz);
        p[5] = (ofs_u8)nl;
        wr16(p + 6, vlen);
        memcpy(p + 8, name, nl);
        fmemcpy(p + 9 + nl, val, vlen);
        total += esz;
    }
    /* room in the base record (rec2) */
    if ((rc = load_rec(v, f->first, v->rec2, &v->rec2_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    b = v->rec2;
    info = (ofs_u8 *)find_attr(v, b, AT_EAINFO, 0);
    ea = (ofs_u8 *)find_attr(v, b, AT_EA, 0);
    if ((info && (info[8] || rd32(info + 4) < 0x20)) || (!info && ea)) return OFS_NTFS_EBAD;
    used = rd32(b + 0x18);
    if (info) used -= rd32(info + 4);
    if (ea) used -= rd32(ea + 4);
    room = total ? 0x20 + ((0x18 + total + 7) & ~7UL) : 0;
    if (used + room > rd32(b + 0x1C) || rd32(b + 0x1C) > v->rec_size) return OFS_NTFS_ENOSPACE;
    if ((rc = log_reset(v))) return rc;
    if (!total) {
        if (ea) attr_remove(b, ea);
        if ((info = (ofs_u8 *)find_attr(v, b, AT_EAINFO, 0))) attr_remove(b, info);
    } else {
        if (!info) {
            if ((rc = attr_insert(v, b, AT_EAINFO, 0x20, &info))) { v->rec2_no = NONE; return rc; }
            wr16(info + 0x0A, 0x18);
            wr32(info + 0x10, 8);
            wr16(info + 0x14, 0x18);
        }
        if (!(ea = (ofs_u8 *)find_attr(v, b, AT_EA, 0))) {
            if ((rc = attr_insert(v, b, AT_EA, 0x18, &ea))) { v->rec2_no = NONE; return rc; }
            wr16(ea + 0x0A, 0x18);
            wr16(ea + 0x14, 0x18);
        }
        if ((rc = attr_resize(v, b, ea, (0x18 + total + 7) & ~7UL))) { v->rec2_no = NONE; return rc; }
        wr32(ea + 0x10, total);
        memcpy(ea + 0x18, ean, total);
        for (i = 0x18 + total; i < rd32(ea + 4); ++i) ea[i] = 0;
        info = (ofs_u8 *)find_attr(v, b, AT_EAINFO, 0);
        wr16(info + 0x18, (ofs_u16)packed);
        wr16(info + 0x1A, (ofs_u16)need);
        wr32(info + 0x1C, total);
    }
    if ((rc = write_rec(v, f->first, b))) { v->rec2_no = NONE; return rc; }
    /* the record changed time; the unpacked size into the $FILE_NAMEs */
    c.at = 0x10; c.time = time; c.date = date; c.cs10 = 0; c.attr = -1;
    if (!date) c.at = -1;
    return finish_si(v, f, 0, 0, 0, &c, &total);
}

/* A named data stream made, empty and resident, in f's base record (in
   the attribute order Windows keeps: by type, then by name, the unnamed
   one first); *out opened.  Removed: its clusters free, the attribute
   out of the record. */
static int stream_name_ok(const ofs_u16 *name, unsigned len)
{
    unsigned i;
    if (!len || len > 255) return 0;
    for (i = 0; i < len; ++i)
        if (!name[i] || name[i] == ':' || name[i] == '/' || name[i] == '\\') return 0;
    return 1;
}

/* -1, 0, 1: the stored name nm (len units) against name, folded */
static int name_cmp(const ofs_u8 *nm, unsigned nl, const ofs_u16 *name, unsigned len)
{
    unsigned i;
    for (i = 0; i < nl && i < len; ++i) {
        ofs_u16 x = fold(rd16(nm + 2 * i)), y = fold(name[i]);
        if (x != y) return x < y ? -1 : 1;
    }
    return nl < len ? -1 : nl > len;
}

int ofs_ntfs_stream_create(struct ofs_ntfs *v, struct ofs_ntfs_file *f, const ofs_u16 *name, unsigned len,
                           ofs_u16 time, ofs_u16 date, struct ofs_ntfs_file *out)
{
    ofs_u8 *b, *a;
    ofs_u32 used, alloc, at, alen, nlen = (2UL * len + 7) & ~7UL, need = 0x18 + nlen;
    unsigned i;
    int rc;
    if (!v->write) return OFS_NTFS_EROFS;
    if (f->first < 16) return OFS_NTFS_EROFS;
    if (!stream_name_ok(name, len)) return OFS_NTFS_ENAME;
    rc = ofs_ntfs_stream(v, f, name, len, out);
    if (rc == OFS_NTFS_OK) return OFS_NTFS_EEXIST;
    if (rc != OFS_NTFS_ENOATTR) return rc;
    if ((rc = log_reset(v))) return rc;         /* first: it uses rec2 */
    if ((rc = load_rec(v, f->first, v->rec2, &v->rec2_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    b = v->rec2;
    if (find_attr(v, b, AT_LIST, SEL_NONE)) return OFS_NTFS_ENOSPACE;   /* the list would need it too */
    used = rd32(b + 0x18); alloc = rd32(b + 0x1C);
    if (alloc > v->rec_size || used > alloc) return OFS_NTFS_EBAD;
    if (used + need > alloc) return OFS_NTFS_ENOSPACE;
    for (at = rd16(b + 0x14); at + 8 <= used && rd32(b + at) != AT_END; at += alen) {
        alen = rd32(b + at + 4);
        if (alen < 0x18 || at + alen > used) return OFS_NTFS_EBAD;
        if (rd32(b + at) > AT_DATA) break;
        if (rd32(b + at) == AT_DATA && b[at + 9] &&
            name_cmp(b + at + rd16(b + at + 0x0A), b[at + 9], name, len) > 0) break;
    }
    if (at + 8 > used) return OFS_NTFS_EBAD;
    memmove(b + at + need, b + at, used - at);
    a = b + at;
    memset(a, 0, need);
    wr32(a, AT_DATA);
    wr32(a + 4, need);
    a[9] = (ofs_u8)len;
    wr16(a + 0x0A, 0x18);
    wr16(a + 0x0E, rd16(b + 0x28));             /* the next attribute id */
    wr16(b + 0x28, (ofs_u16)(rd16(b + 0x28) + 1));
    wr16(a + 0x14, (ofs_u16)need);              /* the (empty) value after the name */
    for (i = 0; i < len; ++i) wr16(a + 0x18 + 2 * i, name[i]);
    wr32(b + 0x18, used + need);
    if ((rc = write_rec(v, f->first, b))) return rc;
    memset(out, 0, sizeof(*out));
    out->first = f->first;
    out->sname = stream_sel(name, len);
    out->nofat = 1;
    return finish(v, out, time, date, 0);
}

int ofs_ntfs_stream_remove(struct ofs_ntfs *v, struct ofs_ntfs_file *f, const ofs_u16 *name, unsigned len,
                           ofs_u16 time, ofs_u16 date)
{
    struct ofs_ntfs_run *rs = (struct ofs_ntfs_run *)v->idx;
    struct ofs_ntfs_file s;
    unsigned n = 0;
    ofs_u8 *a;
    int rc;
    if (!v->write) return OFS_NTFS_EROFS;
    if (f->first < 16) return OFS_NTFS_EROFS;
    if ((rc = ofs_ntfs_stream(v, f, name, len, &s))) return rc;
    if ((rc = log_reset(v))) return rc;         /* before base_data: it uses rec2 */
    if ((rc = base_data(v, &s, &a))) return rc;
    if (a[8]) {
        v->idx_no = NONE;                       /* idx holds the runs */
        if ((rc = runs_get(a, rs, &n)) || (rc = cut_runs(v, rs, &n, 0))) return rc;
    }
    attr_remove(v->rec2, a);
    if ((rc = write_rec(v, f->first, v->rec2))) return rc;
    return finish(v, &s, time, date, 0);
}

#ifdef OFS_NTFS_HAS_RELOCATE
/* ---- defragmenting: moving a non-resident attribute ----
   The attribute's runlist is rewritten in its record with the record's
   update sequence number kept: each 512-byte block of a record carries
   that number by itself, so when the new mapping pairs change one block
   only, writing that block switches the attribute at once (a sector is
   never written in part).  The attribute keeps its length (the new pairs,
   one run, are not longer than the old ones; zeros after them), so
   nothing else in the record moves.  Order: the new clusters marked in
   $Bitmap, the data copied, the block written, the old clusters freed: a
   power loss leaves at worst clusters marked that nothing uses. */

int ofs_ntfs_records(struct ofs_ntfs *v, ofs_u32 *n)
{
    const ofs_u8 *a;
    int rc;
    if ((rc = load_rec(v, 0, v->rec, &v->rec_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    if (!(a = find_attr(v, v->rec, AT_DATA, 0)) || !a[8]) return OFS_NTFS_EBAD;
    *n = (ofs_u32)(rd64(a + 0x30) / v->rec_size);
    return OFS_NTFS_OK;
}

/* b's update sequence as on the disk, its number kept (usa_open undoes it) */
static int usa_keep(ofs_u8 *b, unsigned size)
{
    unsigned ofs = rd16(b + 4), cnt = rd16(b + 6), i;
    ofs_u16 usn;
    if (cnt != size / 512 + 1 || ofs + 2 * cnt > 512) return OFS_NTFS_EBAD;
    usn = rd16(b + ofs);
    for (i = 1; i < cnt; ++i) {
        b[ofs + 2 * i] = b[i * 512 - 2];
        b[ofs + 2 * i + 1] = b[i * 512 - 1];
        wr16(b + i * 512 - 2, usn);
    }
    return OFS_NTFS_OK;
}

/* the record in rec (fixups undone) with attribute off on one run of
   total clusters at lcn: into rec2 as the disk has it; *blk the block that
   differs, OFS_NTFS_ENOSPACE when more than one would (rec stays) */
static int reloc_rec(struct ofs_ntfs *v, unsigned off, ofs_u32 lcn, ofs_u32 total, unsigned *blk)
{
    ofs_u8 *a = v->rec2 + off;
    struct ofs_ntfs_run nr;
    unsigned mpoff, alen, i, diff = 0;
    int rc;
    nr.vcn = 0; nr.len = total; nr.lcn = lcn;
    v->rec2_no = NONE;
    memcpy(v->rec2, v->rec, v->rec_size);
    mpoff = rd16(a + 0x20); alen = (unsigned)rd32(a + 4);
    if (mpoff + runs_put(&nr, 1, 0) > alen) return OFS_NTFS_ENOSPACE;
    memset(a + mpoff, 0, alen - mpoff);
    runs_put(&nr, 1, a + mpoff);
    if ((rc = usa_keep(v->rec2, v->rec_size)) || (rc = usa_keep(v->rec, v->rec_size))) return rc;
    *blk = 0;
    for (i = 0; i < v->rec_size / 512u; ++i)
        if (memcmp(v->rec + i * 512, v->rec2 + i * 512, 512)) { *blk = i; ++diff; }
    usa_open(v->rec);
    return diff > 1 ? OFS_NTFS_ENOSPACE : OFS_NTFS_OK;
}

/* whether attribute off of record no in rec, with the runs rs, may move:
   not a system file, no attribute list, not compressed nor sparse, lowest
   VCN 0, every run allocated, one run fits where the pairs are */
static int movable(struct ofs_ntfs *v, ofs_u32 no, unsigned off, const struct ofs_ntfs_run *rs, unsigned n)
{
    const ofs_u8 *a = v->rec + off;
    unsigned i, blk;
    ofs_u32 total = 0;
    if (no < 16 || !n || find_attr(v, v->rec, AT_LIST, 0) || rd16(a + 0x0C) & 0x80FF || rd32(a + 0x10) ||
        rd32(a + 0x14))
        return 0;
    for (i = 0; i < n; ++i) {
        if (rs[i].lcn == NONE) return 0;
        total += rs[i].len;
    }
    /* at the worst place (the highest cluster): one block only? */
    return !reloc_rec(v, off, v->clusters - total, total, &blk);
}

int ofs_ntfs_extent(struct ofs_ntfs *v, ofs_u32 no, unsigned *pos, struct ofs_ntfs_ext *x)
{
    struct ofs_ntfs_run *rs = (struct ofs_ntfs_run *)v->idx;
    const ofs_u8 *a;
    ofs_u32 alen, t, prev;
    unsigned n, i, off;
    int rc;
    if ((rc = load_rec(v, no, v->rec, &v->rec_no))) return rc;
    if (rd32(v->rec + 0x20) || rd16(v->rec + 0x24)) return OFS_NTFS_END;   /* an extension record */
    for (off = *pos ? *pos : rd16(v->rec + 0x14); off + 8 <= v->rec_size; off += alen) {
        a = v->rec + off;
        if ((t = rd32(a)) == AT_END) break;
        alen = rd32(a + 4);
        if (alen < 0x18 || alen > v->rec_size - off) return OFS_NTFS_EBAD;
        if (!a[8]) continue;
        if (alen < 0x40) return OFS_NTFS_EBAD;
        v->idx_no = NONE;
        memset(x, 0, sizeof(*x));
        if ((rc = runs_get(a, rs, &n))) {
            if (rc != OFS_NTFS_ENOSPACE) return rc;
            x->count = NONE;                    /* too many runs to tell */
        } else {
            for (prev = NONE, i = 0; i < n; ++i) {
                if (rs[i].lcn == NONE) continue;
                if (!x->count) x->first = rs[i].lcn;
                else if (rs[i].lcn != prev) x->frag = 1;
                x->count += rs[i].len;
                prev = rs[i].lcn + rs[i].len;
            }
            if (!x->count) continue;
            x->movable = (ofs_u8)movable(v, no, off, rs, n);
        }
        x->off = (ofs_u16)off;
        x->type = t;
        x->dir = (ofs_u8)(t == AT_IALLOC || (t == AT_BITMAP && rd16(v->rec + 0x16) & 2));
        *pos = off + (unsigned)alen;
        return OFS_NTFS_OK;
    }
    return OFS_NTFS_END;
}

static int bm_used(struct ofs_ntfs *v, ofs_u32 c, int *used)
{
    ofs_u8 *s;
    int rc;
    if (c >= v->clusters) return OFS_NTFS_EBAD;
    if ((rc = bm_sector(v, c, &s))) return rc;
    *used = s[c >> 3 & 511] >> (c & 7) & 1;
    return OFS_NTFS_OK;
}

int ofs_ntfs_relocate(struct ofs_ntfs *v, ofs_u32 no, unsigned off, ofs_u32 to, ofs_ntfs_freed_fn freed, void *ctx)
{
    struct ofs_ntfs_run *rs = (struct ofs_ntfs_run *)v->idx, r;
    unsigned n, i, blk, per, sh = v->sshift - 9u;
    ofs_u32 total = 0, k, c, run;
    ofs_lba src, dst;
    const ofs_u8 *a;
    int rc, u;
    if (!v->write || !v->bm_nruns) return OFS_NTFS_EROFS;
    /* the attribute and its runs; the switch must take one block */
    v->rec_no = NONE;
    if ((rc = load_rec(v, no, v->rec, &v->rec_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    a = v->rec + off;
    if (rd32(v->rec + 0x20) || off < rd16(v->rec + 0x14) || off + 0x40 > v->rec_size || !a[8] ||
        rd32(a + 4) > v->rec_size - off)
        return OFS_NTFS_EBAD;
    v->idx_no = NONE;
    if ((rc = runs_get(a, rs, &n))) return rc;
    for (i = 0; i < n; ++i) total += rs[i].len;
    if (!movable(v, no, off, rs, n) || (rc = reloc_rec(v, off, to, total, &blk)))
        return OFS_NTFS_ENOSPACE;
    for (c = 0; c < total; ++c) {
        if ((rc = bm_used(v, to + c, &u))) return rc;
        if (u) return OFS_NTFS_EFULL;
    }
    /* the new clusters taken (log_reset reads through rec and rec2) */
    if ((rc = log_reset(v)) || (rc = bm_set(v, to, total, 1))) return rc;
    /* the data, a device sector at a time, run by run of the record */
    v->rec_no = NONE;
    if ((rc = load_rec(v, no, v->rec, &v->rec_no))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
    a = v->rec + off;
    per = 1u << (v->cshift - sh);               /* device sectors per cluster */
    v->idx_no = NONE;
    for (k = 0; k < total; k += run) {
        if ((rc = attr_run(a, k, &r))) return rc == OFS_NTFS_END ? OFS_NTFS_EBAD : rc;
        run = r.len - (k - r.vcn);
        src = ((ofs_lba)(r.lcn + (k - r.vcn)) << v->cshift) >> sh;
        dst = ((ofs_lba)(to + k) << v->cshift) >> sh;
        for (c = 0; c < run * per; ++c) {
            if (v->read(v->dev, v->start + src + c, v->idx)) return OFS_NTFS_EIO;
            if (v->write(v->dev, v->start + dst + c, v->idx)) return OFS_NTFS_EWRITE;
        }
    }
    /* the switch: the block of the record that differs */
    if ((rc = reloc_rec(v, off, to, total, &blk))) return rc;
    if ((rc = mft_sector(v, no * (v->rec_size / 512u) + blk, &dst))) return rc;
    if ((rc = blk_patch(v, dst, 0, v->rec2 + blk * 512, 512))) return rc;
    v->rec2_no = NONE;
    /* the old clusters free: the runs of the record as it was (rec) */
    v->rec_no = NONE;
    if ((rc = runs_get(v->rec + off, rs, &n))) return rc;
    for (i = 0; i < n; ++i) {
        if ((rc = bm_set(v, rs[i].lcn, rs[i].len, 0))) return rc;
        if (freed) freed(ctx, rs[i].lcn, rs[i].len);
    }
    v->idx_no = NONE;
    return OFS_NTFS_OK;
}
#endif
#endif
