/* NTFS recovery; what it does is described in include/ofs/fat_recover.h.
   It only reads the volume, and depends on neither the reader (ntfs.c) nor
   the directory indexes: the tree comes from the $FILE_NAME of every MFT
   record (its parent directory), so a damaged index loses nothing.
   Work memory: four bytes per MFT record (its parent and three flags),
   then, for CHAINS, a bit per cluster that some record uses, and for
   CHAINS or DELETED a copy of $Bitmap. */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "ofs/fat_recover.h"

#define FAR OFS_FATREC_FAR
#ifdef __WATCOMC__
#define MAXREC  1024                     /* bytes per MFT record */
#define ALMAX   2048                     /* an attribute list */
#define MFTRUNS 128
#else
#define MAXREC  4096
#define ALMAX   65536
#define MFTRUNS 4096
#endif
#define MAXDEPTH 64
#define PATHMAX  1024
#define CHUNK    4096                    /* LZNT1 */
#define NONE     0xFFFFFFFFUL
#define NOSEC    ((ofs_lba)-1)
#define ROOT     5
#define FIRST    16                      /* the first record that is not a system file */
#define T_SI     0x10UL
#define T_LIST   0x20UL
#define T_FNAME  0x30UL
#define T_DATA   0x80UL
#define T_END    0xFFFFFFFFUL
#define LOST     "\\LOST"
#define DELETED  "\\DELETED"

/* a record's entry: its parent directory and what it is */
#define E_NAMED  0x80000000UL            /* a base record with a $FILE_NAME */
#define E_DIR    0x40000000UL
#define E_INUSE  0x20000000UL
#define E_PARENT 0x0FFFFFFFUL
#define MAXNREC  0x0FFFFFFFUL

struct mrun { ofs_u32 vblk, len; ofs_lba lblk; };   /* $MFT in blocks of 512 bytes */

/* the runs of one attribute's extent */
struct runit { const ofs_u8 *p, *end; ofs_u32 lcn; };

/* the clusters of a $DATA, over its extents (an attribute list) */
struct cit {
    ofs_u32 no;                          /* the base record (in rec) */
    int list;                            /* the extents come from alist */
    unsigned lpos;                       /* the next entry of it */
    struct runit ri;
    ofs_u32 vcn, rlcn, rlen;             /* the next VCN, the rest of the run */
    int more;                            /* runs left in ri */
};

static struct ofs_fatrec *R;
static ofs_u8 rec[MAXREC], nbuf[MAXREC], ext[MAXREC], alist[ALMAX], chunk[CHUNK], data[512], cblk[512];
static ofs_u32 alist_len, cblk_no;
static ofs_lba dsec, vblocks;
static unsigned bshift, cshift;          /* device sector, cluster: blocks as shifts */
static ofs_u32 cb, rs, nrec, nclu, mrecs;
static struct mrun mft[MFTRUNS];
static unsigned nmft;
static ofs_u32 bm_a, bm_b;               /* the cluster bit maps in work memory (NONE: none) */
static char text[PATHMAX + 120];
static char path[PATHMAX], made[PATHMAX], dpath[PATHMAX];
static ofs_u32 dpath_no;                 /* the directory dpath is the path of */
static int dpath_del;
static ofs_u32 lost_no;

static ofs_u16 rd16(const ofs_u8 *p) { return (ofs_u16)(p[0] | p[1] << 8); }
static ofs_u32 rd32(const ofs_u8 *p) { return rd16(p) | (ofs_u32)rd16(p + 2) << 16; }
static ofs_u64 rd64(const ofs_u8 *p) { return rd32(p) | (ofs_u64)rd32(p + 4) << 32; }

static void say(int level, const char *fmt, ...)
{
    va_list a;
    if (!R->msg) return;
    va_start(a, fmt);
    vsprintf(text, fmt, a);
    va_end(a);
    R->msg(R->ctx, level, text);
}

static int stopped(void) { return R->stop && R->stop(R->ctx); }

/* ---- work memory ---- */

static ofs_u32 FAR *ent(ofs_u32 no) { return (ofs_u32 FAR *)R->mem(R->ctx, no * 4); }
static int bit(ofs_u32 base, ofs_u32 c)
{
    return *(ofs_u8 FAR *)R->mem(R->ctx, base + (c >> 3)) >> (unsigned)(c & 7) & 1;
}
static void set(ofs_u32 base, ofs_u32 c)
{
    *(ofs_u8 FAR *)R->mem(R->ctx, base + (c >> 3)) |= (ofs_u8)(1 << (unsigned)(c & 7));
}

static void zero(ofs_u32 base, ofs_u32 size)
{
    ofs_u32 off, len, i;
    ofs_u8 FAR *p;
    for (off = 0; off < size; off += len) {
        len = R->block - ((base + off) & (R->block - 1));
        if (len > size - off) len = size - off;
        p = (ofs_u8 FAR *)R->mem(R->ctx, base + off);
        for (i = 0; i < len; ++i) p[i] = 0;
    }
}

/* ---- blocks of 512 bytes ---- */

static int blk(ofs_lba b, ofs_u8 *out)
{
    ofs_lba s = b >> bshift;
    if (b >= vblocks) return -1;
    if (dsec != s) {
        dsec = NOSEC;
        if (R->read(R->dev, R->start + s, R->buf)) return -1;
        dsec = s;
    }
    memcpy(out, R->buf + ((unsigned)(b & ((1UL << bshift) - 1)) << 9), 512);
    return 0;
}

/* ---- MFT records ---- */

/* the update sequence undone (a stride that does not match is taken as
   it is: recovery wants what is there) */
static int fixup(ofs_u8 *b, unsigned size)
{
    unsigned off = rd16(b + 4), n = rd16(b + 6), i;
    if (n != size / 512 + 1 || off < 0x28 || off + 2 * n > 512) return -1;
    for (i = 1; i < n; ++i) {
        b[i * 512 - 2] = b[off + 2 * i];
        b[i * 512 - 1] = b[off + 2 * i + 1];
    }
    return 0;
}

/* record no into b: 0, 1 no record there (not FILE), -1 unreadable */
static int rec_read(ofs_u32 no, ofs_u8 *b)
{
    ofs_u32 v = (ofs_u32)((ofs_u64)no * rs >> 9), i, k;
    for (i = 0; i < rs / 512; ++i) {
        for (k = 0; k < nmft; ++k)
            if (v + i >= mft[k].vblk && v + i - mft[k].vblk < mft[k].len) break;
        if (k == nmft || blk(mft[k].lblk + (v + i - mft[k].vblk), b + i * 512)) return -1;
    }
    if (memcmp(b, "FILE", 4) || fixup(b, (unsigned)rs)) return 1;
    return 0;
}

/* the attributes of record b */
static const ofs_u8 *attr_next(const ofs_u8 *b, const ofs_u8 *a)
{
    ofs_u32 at, used = rd32(b + 0x18), len;
    if (used > rs) used = rs;
    if (!a) at = rd16(b + 0x14);
    else at = (ofs_u32)(a - b) + rd32(a + 4);
    if (at + 8 > used || rd32(b + at) == T_END) return 0;
    len = rd32(b + at + 4);
    if (len < 0x18 || len & 7 || at + len > used) return 0;
    if (b[at + 8] && len < 0x40) return 0;
    return b + at;
}

static const ofs_u8 *res_value(const ofs_u8 *a, ofs_u32 *len)
{
    ofs_u32 off = rd16(a + 0x14);
    *len = rd32(a + 0x10);
    if (a[8] || off + *len > rd32(a + 4)) return 0;
    return a + off;
}

/* the best $FILE_NAME of record b (Win32 or POSIX before DOS) */
static const ofs_u8 *fname(const ofs_u8 *b)
{
    const ofs_u8 *a, *v, *best = 0;
    ofs_u32 len;
    for (a = attr_next(b, 0); a; a = attr_next(b, a)) {
        if (rd32(a) != T_FNAME || !(v = res_value(a, &len)) || len < 0x42 || 0x42UL + 2 * v[0x40] > len) continue;
        if (!best || (best[0x41] == 2 && v[0x41] != 2)) best = v;
    }
    return best;
}

static ofs_u32 parent_of(const ofs_u8 *v)
{
    return rd16(v + 4) || rd32(v) > MAXNREC ? NONE : rd32(v);
}

/* ---- runs ---- */

static void run_start(struct runit *it, const ofs_u8 *a)
{
    it->p = a + rd16(a + 0x20);
    it->end = a + rd32(a + 4);
    it->lcn = 0;
    if (it->p > it->end) it->p = it->end;
}

/* the next run: 1 and *lcn (NONE: sparse), *len; 0 the end; -1 damaged */
static int run_next(struct runit *it, ofs_u32 *lcn, ofs_u32 *len)
{
    unsigned h, ls, os, i;
    ofs_u32 l = 0, o = 0;
    if (it->p >= it->end || !(h = *it->p)) return 0;
    ls = h & 15;
    os = h >> 4;
    if (!ls || ls > 8 || os > 8 || it->p + 1 + ls + os > it->end) return -1;
    for (i = 0; i < ls; ++i) {
        if (i >= 4 && it->p[1 + i]) return -1;
        if (i < 4) l |= (ofs_u32)it->p[1 + i] << (8 * i);
    }
    for (i = 0; i < os; ++i) {
        ofs_u8 c = it->p[1 + ls + i];
        if (i >= 4 && c != (o & 0x80000000UL ? 0xFF : 0)) return -1;
        if (i < 4) o |= (ofs_u32)c << (8 * i);
    }
    if (os && os < 4 && it->p[ls + os] & 0x80) o |= 0xFFFFFFFFUL << (8 * os);
    it->p += 1 + ls + os;
    if (!l) return -1;
    *len = l;
    if (!os) *lcn = NONE;
    else {
        it->lcn += o;
        if (it->lcn >= nclu || l > nclu - it->lcn) return -1;     /* past the volume */
        *lcn = it->lcn;
    }
    return 1;
}

/* ---- attribute lists and the extents of $DATA ---- */

/* record no's attribute list into alist (alist_len 0: none) */
static int read_list(const ofs_u8 *b)
{
    const ofs_u8 *a, *v;
    struct runit it;
    ofs_u32 lcn, len, size, got = 0, i;
    alist_len = 0;
    for (a = attr_next(b, 0); a; a = attr_next(b, a)) {
        if (rd32(a) != T_LIST) continue;
        if (!a[8]) {
            if (!(v = res_value(a, &size)) || size > ALMAX) return -1;
            memcpy(alist, v, size);
            alist_len = size;
            return 0;
        }
        if (rd64(a + 0x30) > ALMAX) return -1;
        size = (ofs_u32)rd64(a + 0x30);
        run_start(&it, a);
        while (got < size && run_next(&it, &lcn, &len) > 0) {
            for (i = 0; i < (len << cshift) && got < size; ++i, got += 512) {
                if (lcn == NONE || blk(((ofs_lba)lcn << cshift) + i, data)) return -1;
                memcpy(alist + got, data, size - got < 512 ? size - got : 512);
            }
        }
        if (got < size) return -1;
        alist_len = size;
        return 0;
    }
    return 0;
}

/* the best $FILE_NAME of base record no (in b), else of an extension
   record its attribute list names (into ext) */
static const ofs_u8 *fname_of(ofs_u32 no, const ofs_u8 *b)
{
    const ofs_u8 *v = fname(b), *e;
    unsigned pos;
    ofs_u32 x;
    if (v || read_list(b)) return v;
    for (pos = 0; pos + 0x1A <= alist_len && rd16(alist + pos + 4) >= 0x1A; pos += rd16(alist + pos + 4)) {
        e = alist + pos;
        x = rd32(e + 0x10);
        if (rd32(e) != T_FNAME || rd16(e + 0x14) || x == no || x >= nrec) continue;
        if (!rec_read(x, ext) && rd32(ext + 0x20) == no && !rd16(ext + 0x24) && (v = fname(ext)) != 0) return v;
    }
    return 0;
}

/* the unnamed non-resident $DATA of record b whose lowest VCN is vcn */
static const ofs_u8 *data_in(const ofs_u8 *b, ofs_u32 vcn)
{
    const ofs_u8 *a;
    for (a = attr_next(b, 0); a; a = attr_next(b, a))
        if (rd32(a) == T_DATA && !a[9] && a[8] && rd64(a + 0x10) == vcn) return a;
    return 0;
}

/* the extent of c's $DATA from VCN c->vcn: from the attribute list, the
   record it names (the base one in rec, another into ext) */
static const ofs_u8 *extent(struct cit *c)
{
    const ofs_u8 *e, *b;
    ofs_u32 no;
    if (!c->list) {                      /* one extent, in rec: once */
        if (c->lpos || c->vcn) return 0;
        c->lpos = 1;
        return data_in(rec, 0);
    }
    for (; c->lpos + 0x1A <= alist_len; c->lpos += rd16(alist + c->lpos + 4)) {
        e = alist + c->lpos;
        if (rd16(e + 4) < 0x1A || c->lpos + rd16(e + 4) > alist_len) return 0;
        if (rd32(e) != T_DATA || e[6] || rd64(e + 8) != c->vcn) continue;
        no = rd32(e + 0x10);
        if (rd16(e + 0x14) || no >= nrec) return 0;
        if (no == c->no) b = rec;
        else if (rec_read(no, ext) || rd32(ext + 0x20) != c->no) return 0;
        else b = ext;
        c->lpos += rd16(e + 4);
        return data_in(b, c->vcn);
    }
    return 0;
}

/* the next cluster: 0 and *lcn (NONE: a hole), -1 no more runs */
static int cit_next(struct cit *c, ofs_u32 *lcn)
{
    const ofs_u8 *a;
    ofs_u32 l, n;
    int r;
    while (!c->rlen) {
        r = c->more ? run_next(&c->ri, &l, &n) : 0;
        if (r < 0) return -1;
        if (r > 0) {
            c->rlcn = l;
            c->rlen = n;
            break;
        }
        c->more = 0;
        if (!(a = extent(c))) return -1;
        run_start(&c->ri, a);
        c->more = 1;
    }
    *lcn = c->rlcn;
    if (c->rlcn != NONE) ++c->rlcn;
    --c->rlen;
    ++c->vcn;
    return 0;
}

struct dinfo {
    int resident;
    const ofs_u8 *val;                   /* resident: in rec */
    ofs_u32 vlen;
    ofs_u64 size, init;
    unsigned flags, cu;                  /* compression: a unit of 1 << cu clusters */
    struct cit c;
};

/* record no's (in rec) unnamed $DATA: 0, -1 none or damaged */
static int data_of(ofs_u32 no, struct dinfo *d)
{
    const ofs_u8 *a;
    memset(d, 0, sizeof(*d));
    d->c.no = no;
    if (read_list(rec)) return -1;
    for (a = attr_next(rec, 0); a; a = attr_next(rec, a)) {
        if (rd32(a) != T_DATA || a[9]) continue;
        if (!a[8]) {
            if (!(d->val = res_value(a, &d->vlen))) return -1;
            d->resident = 1;
            d->size = d->init = d->vlen;
            return 0;
        }
        break;
    }
    d->c.list = alist_len != 0;
    if (!(a = extent(&d->c))) return -1;
    d->size = rd64(a + 0x30);
    d->init = rd64(a + 0x38);
    d->flags = rd16(a + 0x0C);
    d->cu = a[0x22];
    /* a size past the allocated one is damaged: the allocated one is what
       the runs were made for */
    if (d->size > rd64(a + 0x28)) d->size = rd64(a + 0x28);
    if (d->init > d->size) d->init = d->size;
    run_start(&d->c.ri, a);
    d->c.more = 1;
    return 0;
}

/* ---- names and paths ---- */

static void put_utf8(char *out, unsigned *n, unsigned max, ofs_u32 u)
{
    if (u < 0x20 || u == '\\' || u == '/' || u == ':' || u == '*' || u == '?' || u == '"' || u == '<' ||
        u == '>' || u == '|')
        u = '_';
    if (u < 0x80) {
        if (*n + 1 < max) out[(*n)++] = (char)u;
    } else if (u < 0x800) {
        if (*n + 2 < max) {
            out[(*n)++] = (char)(0xC0 | u >> 6);
            out[(*n)++] = (char)(0x80 | (u & 0x3F));
        }
    } else if (u < 0x10000UL) {
        if (*n + 3 < max) {
            out[(*n)++] = (char)(0xE0 | u >> 12);
            out[(*n)++] = (char)(0x80 | (u >> 6 & 0x3F));
            out[(*n)++] = (char)(0x80 | (u & 0x3F));
        }
    } else if (*n + 4 < max) {
        out[(*n)++] = (char)(0xF0 | u >> 18);
        out[(*n)++] = (char)(0x80 | (u >> 12 & 0x3F));
        out[(*n)++] = (char)(0x80 | (u >> 6 & 0x3F));
        out[(*n)++] = (char)(0x80 | (u & 0x3F));
    }
}

/* "\name" of record no appended to out (n bytes so far): 0, -1 too long */
static int add_name(char *out, unsigned *n, ofs_u32 no)
{
    const ofs_u8 *v;
    unsigned i, len;
    ofs_u32 u, u2;
    if (*n + 2 >= PATHMAX) return -1;
    out[(*n)++] = '\\';
    if (rec_read(no, nbuf) || !(v = fname_of(no, nbuf))) {
        sprintf(out + *n, "REC%07lu", (unsigned long)no);
        *n += (unsigned)strlen(out + *n);
        return 0;
    }
    len = v[0x40];
    for (i = 0; i < len; ++i) {
        u = rd16(v + 0x42 + 2 * i);
        if (u >= 0xD800 && u < 0xDC00 && i + 1 < len && (u2 = rd16(v + 0x44 + 2 * i)) >= 0xDC00 && u2 < 0xE000) {
            u = 0x10000UL + ((u - 0xD800) << 10) + (u2 - 0xDC00);
            ++i;
        }
        put_utf8(out, n, PATHMAX - 1, u);
    }
    out[*n] = 0;
    return *n + 2 >= PATHMAX ? -1 : 0;
}

/* a directory to put things in: e is its entry (a deleted one: del) */
static int dir_ok(ofs_u32 e, int del)
{
    return (e & E_NAMED) && (e & E_DIR) && (del || (e & E_INUSE));
}

/* the path of record no into path (below \DELETED: del): 0, 1 a system
   file (left out), -1 too long; *lost: its directory chain is broken */
static int path_of(ofs_u32 no, int del, int *lost)
{
    ofs_u32 chain[MAXDEPTH], p, e;
    unsigned depth = 0, n, i;
    *lost = 0;
    chain[depth++] = no;
    p = *ent(no) & E_PARENT;
    while (p != ROOT) {
        if (p < FIRST) return 1;         /* in $Extend, or a system file's */
        if (p >= nrec || !dir_ok(e = *ent(p), del) || depth == MAXDEPTH) {
            *lost = 1;
            break;
        }
        /* the path of this directory known: the rest from it */
        if (p == dpath_no && del == dpath_del) {
            strcpy(path, dpath);
            n = (unsigned)strlen(path);
            for (i = depth; i-- > 0;)
                if (add_name(path, &n, chain[i])) return -1;
            return 0;
        }
        chain[depth++] = p;
        p = e & E_PARENT;
    }
    strcpy(path, del ? DELETED : "");
    if (*lost) strcat(path, LOST);
    n = (unsigned)strlen(path);
    for (i = depth; i-- > 0;) {
        if (add_name(path, &n, chain[i])) return -1;
        if (i == 1) {                    /* the directory of no */
            strcpy(dpath, path);
            dpath_no = chain[1];
            dpath_del = del;
        }
    }
    return 0;
}

/* every directory of p (and p itself when whole) made with the caller */
static int make_dirs(const char *p, int whole)
{
    char sub[PATHMAX];
    unsigned i, n = (unsigned)strlen(p);
    for (i = 1; i <= n; ++i) {
        if (i < n && p[i] != '\\') continue;
        if (i == n && !whole) break;
        memcpy(sub, p, i);
        sub[i] = 0;
        if (!strncmp(made, sub, i) && (made[i] == 0 || made[i] == '\\')) continue;
        if (R->mkdir(R->ctx, sub)) {
            ++R->failed;
            say(OFS_FATREC_ERROR, "%s cannot be made", sub);
            return -1;
        }
        strcpy(made, sub);
    }
    return 0;
}

/* ---- saving ---- */

static void count(ofs_u32 n)
{
    ofs_u32 lo = R->bytes_lo + n;
    if (lo < R->bytes_lo) ++R->bytes_hi;
    R->bytes_lo = lo;
}

/* the DOS form of an NTFS time (UTC) */
static void dos_time(const ofs_u8 *p, ofs_u16 *time, ofs_u16 *date)
{
    ofs_u64 t = rd64(p) / 10000000UL;
    ofs_u32 days, s, y = 1980, m;
    static const unsigned char md[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    *time = *date = 0;
    if (t < 11644473600ULL + 315532800UL) return;    /* before 1980 */
    t -= 11644473600ULL + 315532800UL;
    days = (ofs_u32)(t / 86400);
    s = (ofs_u32)(t % 86400);
    for (;;) {
        ofs_u32 yd = y % 4 ? 365 : 366;
        if (days < yd) break;
        days -= yd;
        if (++y > 2107) return;
    }
    for (m = 0; m < 12; ++m) {
        ofs_u32 l = md[m] + (m == 1 && !(y % 4));
        if (days < l) break;
        days -= l;
    }
    *date = (ofs_u16)((y - 1980) << 9 | (m + 1) << 5 | (days + 1));
    *time = (ofs_u16)((s / 3600) << 11 | (s / 60 % 60) << 5 | (s % 60) / 2);
}

static int out(const void *b, unsigned len)
{
    if (R->write(R->ctx, b, len)) return -1;
    count(len);
    return 0;
}

/* a cluster (NONE: zeros) from byte pos of the file, up to size */
static int put_cluster(ofs_u32 lcn, ofs_u64 *pos, ofs_u64 size, ofs_u64 init)
{
    ofs_u32 i;
    unsigned len;
    for (i = 0; i < (1UL << cshift) && *pos < size; ++i) {
        len = size - *pos < 512 ? (unsigned)(size - *pos) : 512;
        if (lcn == NONE || lcn >= nclu || *pos >= init) memset(data, 0, 512);
        else if (blk(((ofs_lba)lcn << cshift) + i, data)) {
            memset(data, 0, 512);
            ++R->bad;
        }
        if (*pos < init && init - *pos < len) memset(data + (unsigned)(init - *pos), 0, len - (unsigned)(init - *pos));
        if (out(data, len)) return -1;
        *pos += len;
    }
    return 0;
}

/* the LZNT1 stream of a compression unit (its n first clusters lcn) */
static const ofs_u32 *clcn;
static ofs_u32 cpos, cend;

static int cbyte(void)
{
    ofs_u32 b = cpos >> 9;
    ofs_lba lba;
    if (cpos >= cend) return -1;
    if (cblk_no != b) {
        lba = ((ofs_lba)clcn[b >> cshift] << cshift) + (b & ((1UL << cshift) - 1));
        cblk_no = NONE;
        if (clcn[b >> cshift] >= nclu || blk(lba, cblk)) {
            ++R->bad;
            return -1;
        }
        cblk_no = b;
    }
    return cblk[(unsigned)(cpos++ & 511)];
}

/* the chunk with header hdr into chunk[] (zeros where it is damaged) */
static void lznt1(unsigned hdr)
{
    ofs_u32 cstop = cpos + (hdr & 0xFFF) + 1;
    unsigned dst = 0, tag, bit_, tok, lg, i, pt, n;
    int b, b2;
    memset(chunk, 0, CHUNK);
    if (!(hdr & 0x8000)) {
        while (dst < CHUNK && cpos < cstop && (b = cbyte()) >= 0) chunk[dst++] = (ofs_u8)b;
        cpos = cstop;
        return;
    }
    while (cpos < cstop && dst < CHUNK) {
        if ((b = cbyte()) < 0) break;
        tag = (unsigned)b;
        for (bit_ = 0; bit_ < 8 && cpos < cstop && dst < CHUNK; ++bit_, tag >>= 1) {
            if (!(tag & 1)) {
                if ((b = cbyte()) < 0) goto done;
                chunk[dst++] = (ofs_u8)b;
                continue;
            }
            if ((b = cbyte()) < 0 || (b2 = cbyte()) < 0 || !dst) goto done;
            tok = (unsigned)b | (unsigned)b2 << 8;
            for (i = dst - 1, lg = 0; i >= 0x10; i >>= 1) ++lg;
            pt = (tok >> (12 - lg)) + 1;
            n = (tok & (0xFFFu >> lg)) + 3;
            if (pt > dst) goto done;
            for (; n && dst < CHUNK; --n, ++dst) chunk[dst] = chunk[dst - pt];
        }
    }
done:
    cpos = cstop;
}

/* a compressed $DATA, unit by unit */
static int put_compressed(struct dinfo *d, ofs_u64 *pos)
{
    static ofs_u32 lcn[16];
    ofs_u32 per = 1UL << d->cu, i, nalloc, k, nchunks;
    unsigned hdr, len;
    int b, b2;
    if (per > 16 || cb > 4096) {
        say(OFS_FATREC_WARN, "%s: compressed in units of %lu clusters, left out", path, (unsigned long)per);
        return 2;
    }
    nchunks = (per << cshift) * 512 / CHUNK;
    while (*pos < d->size) {
        for (i = 0; i < per; ++i)
            if (cit_next(&d->c, &lcn[i])) {
                if (!i) return 1;        /* the runs end: so does the file */
                lcn[i] = NONE;
            }
        for (nalloc = 0; nalloc < per && lcn[nalloc] != NONE; ++nalloc) ;
        if (nalloc == per) {             /* stored plain */
            for (i = 0; i < per; ++i)
                if (put_cluster(lcn[i], pos, d->size, d->init)) return -1;
            continue;
        }
        clcn = lcn;
        cpos = 0;
        cend = (nalloc << cshift) * 512;
        cblk_no = NONE;
        for (k = 0; k < nchunks && *pos < d->size; ++k) {
            hdr = 0;
            if (cpos + 2 <= cend && (b = cbyte()) >= 0 && (b2 = cbyte()) >= 0) hdr = (unsigned)b | (unsigned)b2 << 8;
            if (!hdr) {
                memset(chunk, 0, CHUNK);
                cend = 0;
            } else lznt1(hdr);
            len = d->size - *pos < CHUNK ? (unsigned)(d->size - *pos) : CHUNK;
            if (*pos >= d->init) memset(chunk, 0, len);
            if (out(chunk, len)) return -1;
            *pos += len;
        }
    }
    return 0;
}

/* record no (in rec) to path */
static void save_file(ofs_u32 no)
{
    struct dinfo d;
    const ofs_u8 *a, *v;
    ofs_u16 time = 0, date = 0;
    ofs_u32 lcn, len;
    ofs_u64 pos = 0;
    int r = 0, broken = 0;
    for (a = attr_next(rec, 0); a; a = attr_next(rec, a))
        if (rd32(a) == T_SI && (v = res_value(a, &len)) && len >= 16) dos_time(v + 8, &time, &date);
    if (data_of(no, &d)) {
        say(OFS_FATREC_WARN, "%s: no readable data, saved empty", path);
        memset(&d, 0, sizeof(d));
        d.resident = 1;
        ++R->guessed;
    }
    if (d.flags & 0x4000) {
        say(OFS_FATREC_WARN, "%s: encrypted, left out", path);
        return;
    }
#ifdef OFS_NARROW
    if (d.size > 0xFFFFFFFFUL) {
        say(OFS_FATREC_WARN, "%s: 4 GB or larger, left out", path);
        return;
    }
#endif
    if (R->create(R->ctx, path, (ofs_fsize)d.size, time, date)) {
        ++R->failed;
        say(OFS_FATREC_ERROR, "%s cannot be made", path);
        return;
    }
    if (d.resident) {
        if (d.vlen && out(d.val, (unsigned)d.vlen)) r = -1;
    } else if (d.flags & 0x00FF) {
        r = put_compressed(&d, &pos);
    } else {
        while (pos < d.size && !r) {
            if (cit_next(&d.c, &lcn)) {
                broken = 1;
                break;
            }
            r = put_cluster(lcn, &pos, d.size, d.init);
        }
    }
    if (r == 1) broken = 1;
    if (broken) {
        say(OFS_FATREC_WARN, "%s: its runs end before its size, saved up to there", path);
        ++R->guessed;
    }
    if (R->close(R->ctx) || r < 0) {
        ++R->failed;
        say(OFS_FATREC_ERROR, "%s cannot be written", path);
        return;
    }
    say(OFS_FATREC_INFO, "%s", path);
    ++R->files;
}

/* record no's clusters all free in $Bitmap (a deleted file not overwritten) */
static int all_free(ofs_u32 no)
{
    struct dinfo d;
    ofs_u32 lcn, n = 0;
    if (data_of(no, &d) || d.resident) return 1;
    while ((ofs_u64)n << cshift << 9 < d.size && !cit_next(&d.c, &lcn)) {
        if (lcn != NONE && lcn < nclu && bit(bm_b, lcn)) return 0;
        ++n;
    }
    return 1;
}

/* ---- the volume ---- */

static int boot_ok(const ofs_u8 *b, ofs_u32 *bps)
{
    unsigned spc = b[0x0D];
    signed char c = (signed char)b[0x40];
    *bps = rd16(b + 0x0B);
    if (memcmp(b + 3, "NTFS    ", 8) || rd16(b + 0x1FE) != 0xAA55) return 0;
    if (*bps < 512 || *bps > OFS_FATREC_MAXSECT || (*bps & (*bps - 1))) return 0;
    cb = spc > 0x80 ? 1UL << (256 - spc) : spc * *bps;
    if (!cb || (cb & (cb - 1)) || cb > 0x200000UL) return 0;
    rs = c < 0 ? 1UL << (unsigned)-c : (ofs_u32)c * cb;
    if (rs < 512 || rs > MAXREC || (rs & (rs - 1))) return 0;
    return rd64(b + 0x28) != 0;
}

/* record 0 from where it was taken (rec0) into b */
static ofs_lba rec0;

static int rec0_read(ofs_u8 *b)
{
    ofs_u32 i;
    for (i = 0; i < rs / 512; ++i)
        if (blk(rec0 + i, b + i * 512)) return -1;
    return memcmp(b, "FILE", 4) || fixup(b, (unsigned)rs) ? 1 : 0;
}

/* $MFT's runs from record 0 in b (b at lblk) */
static int mft_runs(const ofs_u8 *b)
{
    const ofs_u8 *a;
    struct runit it;
    ofs_u32 lcn, len, vcn = 0;
    nmft = 0;
    if (!(a = data_in(b, 0))) return -1;
    mrecs = (ofs_u32)(rd64(a + 0x30) / rs);
    run_start(&it, a);
    while (run_next(&it, &lcn, &len) > 0) {
        if (lcn == NONE || nmft == MFTRUNS) return -1;
        mft[nmft].vblk = vcn << cshift;
        mft[nmft].lblk = (ofs_lba)lcn << cshift;
        mft[nmft].len = len << cshift;
        ++nmft;
        vcn += len;
    }
    return nmft ? 0 : -1;
}

/* the rest of $MFT's runs, from the extension records of its attribute list */
static void mft_more(void)
{
    struct cit c;
    struct runit it;
    const ofs_u8 *a;
    ofs_u32 lcn, len, k;
    if (read_list(rec) || !alist_len) return;
    memset(&c, 0, sizeof(c));
    c.list = 1;
    for (k = 0; k < nmft; ++k) c.vcn += mft[k].len >> cshift;
    while ((a = extent(&c)) != 0) {
        run_start(&it, a);
        while (run_next(&it, &lcn, &len) > 0) {
            if (lcn == NONE || nmft == MFTRUNS) return;
            mft[nmft].vblk = c.vcn << cshift;
            mft[nmft].lblk = (ofs_lba)lcn << cshift;
            mft[nmft].len = len << cshift;
            ++nmft;
            c.vcn += len;
        }
        c.lpos = 0;
    }
}

/* no $MFT: the volume searched for MFT records.  Runs of them in a row
   (up to GAP other blocks between) are pieces of $MFT; where in it a piece
   lies the records that carry their number tell (at 0x2C, NTFS 3.1 headers
   of records in use or with a name: Linux's ntfs3 writes headers without
   it), the most of them, else the boot sector's start of $MFT. */
#define GAP   16                         /* records */
#define BASES 8

static int is_rec(ofs_lba b, ofs_u32 per)
{
    ofs_u32 i;
    if (blk(b, rec) || memcmp(rec, "FILE", 4)) return 0;
    for (i = 1; i < per; ++i)
        if (blk(b + i, rec + i * 512)) return 0;
    return !fixup(rec, (unsigned)rs);
}

static int mft_scan(ofs_lba mft_blk)
{
    ofs_lba b, b0, end, base[BASES], x;
    ofs_u32 step = (rs < cb ? rs : cb) >> 9, per = rs >> 9, no, k, n, votes[BASES], gap, best, lost = 0;
    say(OFS_FATREC_WARN, "$MFT and $MFTMirr are damaged: the volume is searched for MFT records");
    R->searched = 1;
    nmft = 0;
    nrec = 0;
    for (b = 0; b + per <= vblocks;) {
        if (!(b & 0xFFFF) && stopped()) return OFS_FATREC_ESTOP;
        if (!is_rec(b, per)) {
            b += step;
            continue;
        }
        /* a piece: from b0 to end, its records' votes for where it lies */
        n = 0;
        for (b0 = end = b, gap = 0; b + per <= vblocks && gap <= GAP; b += per) {
            if (!is_rec(b, per)) {
                ++gap;
                continue;
            }
            gap = 0;
            end = b + per;
            no = rd32(rec + 0x2C);
            if (rd16(rec + 4) < 0x30 || no > MAXNREC || (!(rd16(rec + 0x16) & 1) && !fname(rec))) continue;
            if ((ofs_lba)no * per > b) continue;
            x = b - (ofs_lba)no * per;
            for (k = 0; k < n && base[k] != x; ++k) ;
            if (k == n && n < BASES) {
                base[n] = x;
                votes[n++] = 0;
            }
            if (k < n) ++votes[k];
        }
        b = end;
        for (best = 0, k = 1; k < n; ++k)
            if (votes[k] > votes[best]) best = k;
        if (n) x = base[best];
        else if (mft_blk >= b0 && mft_blk < end) x = mft_blk;
        else {
            lost += (ofs_u32)((end - b0) / per);
            continue;
        }
        if (b0 < x) b0 = x;
        /* the first piece found for a place wins (not $MFTMirr's copy) */
        for (k = 0; k < nmft; ++k)
            if ((ofs_u32)(b0 - x) < mft[k].vblk + mft[k].len && mft[k].vblk < (ofs_u32)(end - x)) break;
        if (k < nmft) continue;
        if (nmft == MFTRUNS) {
            say(OFS_FATREC_WARN, "$MFT is in more pieces than are kept (%u)", MFTRUNS);
            break;
        }
        mft[nmft].vblk = (ofs_u32)(b0 - x);
        mft[nmft].lblk = b0;
        mft[nmft].len = (ofs_u32)(end - b0);
        ++nmft;
        if ((ofs_u32)((end - x) / per) > nrec) nrec = (ofs_u32)((end - x) / per);
    }
    if (lost) say(OFS_FATREC_WARN, "%lu MFT records found whose place in $MFT is not known", (unsigned long)lost);
    return nmft ? 0 : OFS_FATREC_EBAD;
}

/* $Bitmap into work memory at bm_b: 0, -1 not readable */
static int read_bitmap(void)
{
    struct dinfo d;
    ofs_u32 lcn, i, off = 0, size = (nclu + 7) / 8, n, k;
    if (rec_read(6, rec) || data_of(6, &d) || d.resident) return -1;
    zero(bm_b, size);
    while (off < size) {
        if (cit_next(&d.c, &lcn) || lcn == NONE) return -1;
        for (i = 0; i < (1UL << cshift) && off < size; ++i, off += n) {
            if (blk(((ofs_lba)lcn << cshift) + i, data)) return -1;
            n = size - off < 512 ? size - off : 512;
            for (k = 0; k < n; ++k) *(ofs_u8 FAR *)R->mem(R->ctx, bm_b + off + k) = data[k];
        }
    }
    return 0;
}

/* every cluster record b's non-resident attributes use, in bm_a */
static void mark(const ofs_u8 *b)
{
    const ofs_u8 *a;
    struct runit it;
    ofs_u32 lcn, len, i;
    for (a = attr_next(b, 0); a; a = attr_next(b, a)) {
        if (!a[8]) continue;
        run_start(&it, a);
        while (run_next(&it, &lcn, &len) > 0)
            if (lcn != NONE)
                for (i = 0; i < len && lcn + i < nclu; ++i) set(bm_a, lcn + i);
    }
}

/* clusters $Bitmap marks used that no record uses, run by run */
static void chains(void)
{
    ofs_u32 c, first, n, i;
    ofs_u64 pos, size;
    char name[40];
    for (c = 0; c < nclu;) {
        if (!(c & 0xFFFF) && stopped()) return;
        if (!bit(bm_b, c) || bit(bm_a, c)) {
            ++c;
            continue;
        }
        for (first = c, n = 0; c < nclu && bit(bm_b, c) && !bit(bm_a, c); ++c) ++n;
        sprintf(name, LOST "\\FILE%05lu.CHK", (unsigned long)++lost_no);
        if (make_dirs(LOST, 1)) return;
        size = (ofs_u64)n << cshift << 9;
        if (R->create(R->ctx, name, (ofs_fsize)size, 0, 0)) {
            ++R->failed;
            continue;
        }
        pos = 0;
        for (i = 0; i < n; ++i)
            if (put_cluster(first + i, &pos, size, size)) break;
        if (R->close(R->ctx) || i < n) ++R->failed;
        say(OFS_FATREC_INFO, "%s: clusters %lu-%lu that nothing uses", name, (unsigned long)first,
            (unsigned long)(first + n - 1));
        ++R->lost_chains;
    }
}

int ofs_ntfsrec_run(struct ofs_fatrec *r)
{
    ofs_u32 bps, no, e, need, bmsize;
    ofs_u64 totsec;
    int got, lost, k, del, rc;
    R = r;
    r->bits = 0;
    r->files = r->dirs = r->bytes_lo = r->bytes_hi = r->guessed = r->bad = 0;
    r->lost_dirs = r->lost_chains = r->failed = r->undeleted = r->overwritten = 0;
    r->from_backup = r->texfat = r->searched = 0;
    r->need = 0;
    bshift = 0;
    while ((512UL << bshift) < (r->sector_size ? r->sector_size : 512)) ++bshift;
    vblocks = (ofs_lba)-1;
    dsec = NOSEC;
    made[0] = 0;
    dpath_no = NONE;
    lost_no = 0;

    /* the boot sector, else its backup at the end of the volume */
    if ((got = blk(0, rec)) == 0 && boot_ok(rec, &bps)) ;
    else if (r->sectors && !blk(((ofs_lba)r->sectors - 1) << bshift, rec) && boot_ok(rec, &bps)) {
        r->from_backup = 1;
        say(OFS_FATREC_WARN, "The boot sector is damaged: its backup is taken");
    } else return got ? OFS_FATREC_EIO : OFS_FATREC_EBAD;
    if (bps != 512UL << bshift) {
        say(OFS_FATREC_ERROR, "The volume has sectors of %lu bytes, the disk %u", (unsigned long)bps,
            r->sector_size ? r->sector_size : 512);
        return OFS_FATREC_EBAD;
    }
    cshift = 0;
    while ((512UL << cshift) < cb) ++cshift;
    totsec = rd64(rec + 0x28);
    vblocks = (ofs_lba)((totsec + 1) << bshift);
    if (totsec * bps / cb > 0xFFFFFFF0UL) return OFS_FATREC_EBAD;
    nclu = (ofs_u32)(totsec * bps / cb);
    r->clusters = nclu;
    r->cluster_size = cb;

    /* $MFT from its record 0, else from $MFTMirr's, else searched for */
    {
        ofs_u64 mlcn = rd64(rec + 0x30), mirr = rd64(rec + 0x38);
        ofs_u64 at[2];
        at[0] = mlcn;
        at[1] = mirr;
        for (k = 0; k < 2; ++k) {
            if (at[k] >= nclu) continue;
            rec0 = (ofs_lba)at[k] << cshift;
            if (!rec0_read(nbuf) && !mft_runs(nbuf)) break;
        }
        if (k == 1) {
            r->from_backup = 1;
            say(OFS_FATREC_WARN, "$MFT's first record is damaged: $MFTMirr's is taken");
        }
        if (k < 2) {
            nrec = mrecs;
            memcpy(rec, nbuf, rs);
            mft_more();
        } else if ((rc = mft_scan(mlcn < nclu ? (ofs_lba)mlcn << cshift : NOSEC)) != 0) return rc;
    }
    if (nrec > MAXNREC) nrec = MAXNREC;

    /* work memory: the records, the clusters used, $Bitmap */
    bmsize = (nclu + 8) / 8;
    bm_a = bm_b = NONE;
    need = nrec * 4;
    if (r->flags & OFS_FATREC_CHAINS) {
        bm_a = need;
        need += bmsize;
    }
    if (r->flags & (OFS_FATREC_CHAINS | OFS_FATREC_DELETED)) {
        bm_b = need;
        need += bmsize;
    }
    if (need > r->memsize) {
        r->need = need;
        return OFS_FATREC_EMEM;
    }
    if (bm_b != NONE && read_bitmap()) {
        say(OFS_FATREC_WARN, "$Bitmap cannot be read: no lost clusters saved%s",
            r->flags & OFS_FATREC_DELETED ? ", deleted files taken as not overwritten" : "");
        if (bm_a != NONE) r->flags &= ~OFS_FATREC_CHAINS;
        zero(bm_b, bmsize);
    }
    if (bm_a != NONE) zero(bm_a, bmsize);

    /* every record: its parent, what it is; the clusters it uses */
    for (no = 0; no < nrec; ++no) {
        const ofs_u8 *v;
        if (!(no & 0xFF) && stopped()) return OFS_FATREC_ESTOP;
        *ent(no) = 0;
        /* record 0 as it was taken (the copy in $MFTMirr) */
        if ((rc = no || r->searched ? rec_read(no, rec) : rec0_read(rec)) != 0) {
            if (rc < 0 && !r->searched) ++r->bad;
            continue;
        }
        if ((r->flags & OFS_FATREC_CHAINS) && (rd16(rec + 0x16) & 1)) mark(rec);
        if (rd32(rec + 0x20) || rd16(rec + 0x24) || !(v = fname_of(no, rec)) || parent_of(v) == NONE) continue;
        e = E_NAMED | parent_of(v);
        if (rd16(rec + 0x16) & 1) e |= E_INUSE;
        if (rd16(rec + 0x16) & 2) e |= E_DIR;
        *ent(no) = e;
    }
    /* $MFT itself (its record may be gone when it was searched for) */
    if (r->flags & OFS_FATREC_CHAINS)
        for (k = 0; k < (int)nmft; ++k)
            for (e = 0; e < mft[k].len; e += 1UL << cshift)
                if ((mft[k].lblk + e) >> cshift < nclu) set(bm_a, (ofs_u32)((mft[k].lblk + e) >> cshift));
    if (!(*ent(ROOT) & E_DIR)) say(OFS_FATREC_WARN, "The root directory's record is damaged");

    /* the tree, then (DELETED) what was deleted */
    for (del = 0; del < 2; ++del) {
        if (del && !(r->flags & OFS_FATREC_DELETED)) break;
        dpath_no = NONE;
        for (no = FIRST; no < nrec; ++no) {
            if (!(no & 0xFF) && stopped()) return OFS_FATREC_ESTOP;
            e = *ent(no);
            if (!(e & E_NAMED) || (!(e & E_INUSE)) != del) continue;
            if ((rc = path_of(no, del, &lost)) > 0) continue;
            if (rc < 0) {
                ++r->failed;
                say(OFS_FATREC_ERROR, "Record %lu: its path is too long", (unsigned long)no);
                continue;
            }
            if (lost && (*ent(no) & E_PARENT) != ROOT) {
                ofs_u32 p = *ent(no) & E_PARENT;
                if (p >= nrec || !dir_ok(*ent(p), del)) ++r->lost_dirs;   /* the top of a lost branch */
            }
            if (e & E_DIR) {
                if (make_dirs(path, 1)) continue;
                if (del) ++r->undeleted;
                else ++r->dirs;
                continue;
            }
            if (rec_read(no, rec)) continue;
            if (del && bm_b != NONE && !all_free(no)) {
                ++r->overwritten;
                say(OFS_FATREC_INFO, "%s: its clusters are in use again, left out", path);
                continue;
            }
            if (make_dirs(path, 0)) continue;
            if (rec_read(no, rec)) continue;
            save_file(no);
            if (del) ++r->undeleted;
        }
    }
    if (r->flags & OFS_FATREC_CHAINS) chains();
    return OFS_FATREC_OK;
}
