/* SPDX-License-Identifier: GPL-2.0-or-later */
/* NTFS defragmentation; the order of the writes is described in
   include/ofs/ntfs_defrag.h.  As exfat_defrag.c: the non-resident
   attributes of the MFT's base records are read into a list (16 bytes
   each: first cluster, clusters, record, place in the record), $Bitmap
   into a bit map.  FILES: every fragmented attribute goes to the lowest
   free run that holds it.  FULL: the same first (to the highest), then
   the directories' index blocks and after them the files' data, in the
   order of the MFT, are placed one after the other from the first free
   cluster on; an attribute in the way goes to the highest free run first,
   one that finds no room after those placed stays where it is.
   Clusters of nothing movable (the system files, attributes still
   fragmented or stuck) stay where they are. */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "ofs/ntfs_defrag.h"

/* under DOS without OFS_NTFS_RELOCATE: nothing (an ISO C unit is not empty) */
typedef int ofs_ntdefrag_unit;

#ifdef OFS_NTFS_HAS_RELOCATE

#ifdef __WATCOMC__
#define FMEMSET  _fmemset
#define FMEMMOVE _fmemmove
#else
#define FMEMSET  memset
#define FMEMMOVE memmove
#endif
#define FAR OFS_DEFRAG_FAR

#define NONE     0xFFFFFFFFUL
#define ISIZE    16                     /* bytes per item */
#define F_DIR    1
#define F_FRAG   2
#define F_STUCK  4                      /* not movable */

struct item { ofs_u32 first, count, rec; ofs_u16 off; ofs_u8 flags, pad; };
typedef char item_is_16_bytes[sizeof(struct item) == ISIZE ? 1 : -1];

static struct ofs_ntdefrag *D;
static struct ofs_ntfs V;
static unsigned nitems;
static ofs_u32 nclu, bmsize;
static char text[120];

static void say(const char *fmt, ...)
{
    va_list a;
    if (!D->status) return;
    va_start(a, fmt);
    vsprintf(text, fmt, a);
    va_end(a);
    D->status(D->ctx, text);
}

static void show(ofs_u32 clu, ofs_u32 count, int state) { if (D->map && count) D->map(D->ctx, clu, count, state); }
static int stopped(void) { return D->stop && D->stop(D->ctx); }

/* ntfs.c's errors as DEFRAG's */
static int err(int r)
{
    if (r == OFS_NTFS_OK) return OFS_DEFRAG_OK;
    if (r == OFS_NTFS_EIO || r == OFS_NTFS_EWRITE) return OFS_DEFRAG_EIO;
    return OFS_DEFRAG_EDIR;
}

/* ---- work memory: the bit map, then the list ---- */

static ofs_u8 FAR *at(ofs_u32 off) { return (ofs_u8 FAR *)D->mem(D->ctx, off); }
static struct item FAR *item(ofs_u32 i) { return (struct item FAR *)at(bmsize + i * ISIZE); }

static int used(ofs_u32 c) { return *at(c >> 3) >> (unsigned)(c & 7) & 1; }

int ofs_ntdefrag_used(ofs_u32 clu) { return clu < nclu && used(clu); }

static void set_used(ofs_u32 c, ofs_u32 n, int on)
{
    ofs_u8 FAR *p;
    for (; n; --n, ++c) {
        p = at(c >> 3);
        if (on) *p |= (ofs_u8)(1 << (unsigned)(c & 7));
        else *p &= (ofs_u8)~(1 << (unsigned)(c & 7));
    }
}

/* the first cluster from c on (below end) whose bit is not state */
static ofs_u32 skip(ofs_u32 c, ofs_u32 end, int state)
{
    ofs_u8 all = (ofs_u8)(state ? 0xFF : 0);
    ofs_u8 FAR *p;
    ofs_u32 left;
    while (c < end) {
        if (!(c & 7) && end - c >= 8) {
            p = at(c >> 3);
            left = D->block - ((c >> 3) & (D->block - 1));
            if (*p == all) {
                do { ++p; c += 8; } while (--left && end - c >= 8 && *p == all);
                continue;
            }
        }
        if (used(c) != state) return c;
        ++c;
    }
    return end;
}

/* the lowest run of n free clusters from c on; 0 (the boot sector's
   cluster, never free): none */
static ofs_u32 first_fit(ofs_u32 n, ofs_u32 c)
{
    ofs_u32 b;
    for (;; c = b) {
        if ((c = skip(c, nclu, 1)) >= nclu) return 0;
        b = skip(c, nclu, 0);
        if (b - c >= n) return c;
    }
}

/* n free clusters at the end of the highest free run from c on that holds them; 0: none */
static ofs_u32 last_fit(ofs_u32 n, ofs_u32 c)
{
    ofs_u32 b, t = 0;
    for (;; c = b) {
        if ((c = skip(c, nclu, 1)) >= nclu) return t;
        b = skip(c, nclu, 0);
        if (b - c >= n) t = b - n;
    }
}

/* the first position k of the sorted list (n entries) whose attribute
   starts at first or later */
static unsigned pos_of(ofs_u32 first, unsigned n)
{
    unsigned lo = 0, mid;
    while (lo < n) {
        mid = lo + (n - lo) / 2;
        if (item(D->order[mid])->first < first) lo = mid + 1; else n = mid;
    }
    return lo;
}

/* the movable attribute that holds cluster c, NONE */
static ofs_u32 owner(ofs_u32 c)
{
    unsigned k = pos_of(c + 1, nitems);
    struct item FAR *it;
    if (!k) return NONE;
    it = item(D->order[k - 1]);
    if (it->flags & (F_FRAG | F_STUCK) || c >= it->first + it->count) return NONE;
    return D->order[k - 1];
}

/* item i starts at first now: its place in the sorted list */
static void resort(ofs_u32 i, ofs_u32 first)
{
    unsigned k = pos_of(item(i)->first, nitems);
    while (k < nitems && D->order[k] != i) ++k;
    FMEMMOVE(D->order + k, D->order + k + 1, (nitems - k - 1) * sizeof(ofs_defrag_idx));
    item(i)->first = first;
    k = pos_of(first, nitems - 1);
    FMEMMOVE(D->order + k + 1, D->order + k, (nitems - 1 - k) * sizeof(ofs_defrag_idx));
    D->order[k] = (ofs_defrag_idx)i;
}

static void sort(void)
{
    unsigned gap, i, j;
    ofs_defrag_idx v;
    ofs_u32 f;
    for (i = 0; i < nitems; ++i) D->order[i] = (ofs_defrag_idx)i;
    for (gap = nitems / 2; gap; gap /= 2)
        for (i = gap; i < nitems; ++i) {
            v = D->order[i]; f = item(v)->first;
            for (j = i; j >= gap && item(D->order[j - gap])->first > f; j -= gap) D->order[j] = D->order[j - gap];
            D->order[j] = v;
        }
}

/* ---- reading the volume ---- */

/* $Bitmap into the bit map */
static int read_bitmap(void)
{
    static ofs_u8 b[512];
    struct ofs_ntfs_ent e;
    ofs_u32 off, i, c;
    ofs_u16 done;
    int r;
    memset(&e, 0, sizeof(e));
    e.file.first = 6;
    if ((r = ofs_ntfs_stat(&V, &e)) != 0) return err(r);
    if (e.file.nofat || e.file.size < (nclu + 7) / 8) return OFS_DEFRAG_EDIR;
    for (off = 0; off < bmsize; off += 512) {
        if ((r = ofs_ntfs_read(&V, &e.file, off, b, 512, &done)) != 0) return err(r);
        for (i = 0; i < 512 && off + i < bmsize; ++i) {
            c = (off + i) * 8;
            if (c + 8 > nclu) b[i] &= (ofs_u8)((1u << (unsigned)(c < nclu ? nclu - c : 0)) - 1);
            *at(off + i) = b[i];
            for (; b[i]; b[i] &= (ofs_u8)(b[i] - 1)) ++D->used;
        }
    }
    return 0;
}

/* the non-resident attributes of every base record */
static int scan(void)
{
    struct ofs_ntfs_ext x;
    struct item FAR *it;
    ofs_u32 nrec, no;
    unsigned pos;
    int r;
    if ((r = ofs_ntfs_records(&V, &nrec)) != 0) return err(r);
    for (no = 0; no < nrec; ++no) {
        if (!(no & 1023)) say("Reading the MFT: record %lu of %lu", (unsigned long)no, (unsigned long)nrec);
        for (pos = 0;;) {
            r = ofs_ntfs_extent(&V, no, &pos, &x);
            if (r == OFS_NTFS_END) break;
            if (r == OFS_NTFS_EBAD && !pos) break;     /* a record not in use, damaged: no attributes */
            if (r) return err(r);
            if (x.count == NONE) { ++D->stuck; ++D->fragmented; continue; }
            if (x.first >= nclu || x.count > nclu - x.first) return OFS_DEFRAG_EDIR;
            if (nitems >= D->maxitems || (ofs_defrag_idx)(nitems + 1) == 0 ||
                bmsize + (nitems + 1UL) * ISIZE > D->memsize) return OFS_DEFRAG_EMEM;
            it = item(nitems++);
            it->first = x.first; it->count = x.count; it->rec = no; it->off = x.off;
            it->flags = (ofs_u8)((x.dir ? F_DIR : 0) | (x.frag ? F_FRAG : 0) | (x.movable ? 0 : F_STUCK));
            it->pad = 0;
            if (x.dir) ++D->dirs; else ++D->files;
            if (x.frag) ++D->fragmented;
            if (x.frag && !x.movable) ++D->stuck;
        }
    }
    return 0;
}

/* ---- moving an attribute ---- */

static void freed(void *ctx, ofs_u32 lcn, ofs_u32 len)
{
    (void)ctx;
    set_used(lcn, len, 0);
    show(lcn, len, OFS_DEFRAG_FREE);
}

static int move(ofs_u32 i, ofs_u32 t)
{
    struct item FAR *it = item(i);
    ofs_u32 n = it->count;
    int r;
    show(it->first, n, OFS_DEFRAG_READ);
    if ((r = ofs_ntfs_relocate(&V, it->rec, it->off, t, freed, 0)) != 0) return err(r);
    set_used(t, n, 1);
    resort(i, t);
    it->flags &= (ofs_u8)~F_FRAG;
    ++D->moves; D->moved += n;
    show(t, n, OFS_DEFRAG_USED);
    return 0;
}

/* every fragmented attribute to the lowest free run that holds it, or
   with to_end to the highest (FULL places them after) */
static int unfragment(int to_end)
{
    struct item FAR *it;
    ofs_u32 i, t, left = D->fragmented - D->stuck;
    int r;
    for (i = 0; i < nitems; ++i) {
        it = item(i);
        if ((it->flags & (F_FRAG | F_STUCK)) != F_FRAG) continue;
        say("Joining fragmented files: %lu left", (unsigned long)(left ? left-- : 0));
        if (!(t = to_end ? last_fit(it->count, 1) : first_fit(it->count, 1))) continue;
        if (stopped()) return OFS_DEFRAG_ESTOP;
        if ((r = move(i, t)) != 0) return r;
    }
    return 0;
}

static int full(void)
{
    struct item FAR *it;
    ofs_u32 p, p0, c, n, t, k, o;
    unsigned pass, placed = 0;
    int r;
    p = skip(0, nclu, 1);               /* the first free cluster: what is before it stays */
    for (pass = 0; pass < 2; ++pass)    /* index blocks, then data */
        for (k = 0; k < nitems; ++k) {
            it = item(k);
            if ((it->flags & F_DIR ? 0u : 1u) != pass || it->flags & F_STUCK) continue;
            n = it->count;
            say("Placing %s %u of %u", pass ? "files" : "directories", ++placed, nitems);
            for (p0 = p;;) {
                D->done = p;
                if (it->first == p && !(it->flags & F_FRAG)) { p += n; break; }
                if (it->first < p && !(it->flags & F_FRAG)) break;   /* placed before (a used gap) */
                if (n > nclu - p) { p = p0; break; }   /* no room after p: it stays */
                if ((c = skip(p, p + n, 0)) == p + n) {
                    if (stopped()) return OFS_DEFRAG_ESTOP;
                    if ((r = move(k, p)) != 0) return r;
                    p += n;
                    break;
                }
                if ((o = owner(c)) == NONE) { p = c + 1; continue; }   /* stays where it is */
                /* the attribute in the way to the end */
                if (!(t = last_fit(item(o)->count, p + n))) {
                    say("Not enough free space to go on");
                    return 0;
                }
                if (stopped()) return OFS_DEFRAG_ESTOP;
                if ((r = move(o, t)) != 0) return r;
            }
        }
    D->done = p;
    return 0;
}

int ofs_ntdefrag_run(struct ofs_ntdefrag *d)
{
    ofs_u32 i;
    int r, rc;
    D = d;
    d->used = d->files = d->dirs = d->fragmented = d->fragmented_after = d->stuck = 0;
    d->moves = d->moved = d->done = 0;
    nitems = 0;
    if ((r = ofs_ntfs_mount(&V, d->read, d->dev, d->start, d->sshift, d->cp, d->buf)) != 0)
        return r == OFS_NTFS_EIO ? OFS_DEFRAG_EIO : OFS_DEFRAG_EBAD;
    /* not cleanly unmounted, a $LogFile to replay, hibernated: check it first */
    if (d->mode != OFS_DEFRAG_ANALYZE && (r = ofs_ntfs_set_write(&V, d->write)) != 0)
        return r == OFS_NTFS_EIO ? OFS_DEFRAG_EIO : OFS_DEFRAG_EDIR;
    nclu = V.clusters;
    d->clusters = nclu;
    d->cluster_size = 512UL << V.cshift;
    bmsize = ((nclu + 7) / 8 + ISIZE - 1) & ~(ofs_u32)(ISIZE - 1);
    if (bmsize > d->memsize) return OFS_DEFRAG_EMEM;
    say("Reading the allocation bitmap");
    if ((r = read_bitmap()) != 0) return r;
    show(0, nclu, OFS_DEFRAG_USED);
    if ((r = scan()) != 0) return r;
    sort();
    if (d->mode == OFS_DEFRAG_ANALYZE) { d->fragmented_after = d->fragmented; return 0; }
    rc = unfragment(d->mode == OFS_DEFRAG_FULL);
    if (!rc && d->mode == OFS_DEFRAG_FULL) rc = full();
    d->fragmented_after = d->stuck;
    for (i = 0; i < nitems; ++i)
        if ((item(i)->flags & (F_FRAG | F_STUCK)) == F_FRAG) ++d->fragmented_after;
    return rc;
}
#endif
