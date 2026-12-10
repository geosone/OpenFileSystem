/* Named data streams through the common interface (src/vol.c) on an NTFS
   image of tests/stream_host.sh: A.TXT with a stream "kept" ntfscp wrote
   (its bytes in KEPT).
     stream_test IMAGE SECTOR_SIZE KEPT OUTDIR
   Lists A.TXT's streams and reads "kept" back; makes "neu" (written,
   grown out of the record, cut back), "Klein" (removed again) on A.TXT
   and "zz" on a new directory D; refuses a second "neu", a name with ':' and an absent
   stream; "NEU" opens "neu". A.TXT's own data and size stay. What the
   streams hold at the end goes to OUTDIR/neu.bin and OUTDIR/zz.bin for
   ntfscat to compare. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "testcp.h"
#include "ofs/vol.h"

static FILE *img;
static unsigned ssize;

static int rd(void *dev, ofs_lba lba, void *buf)
{
    (void)dev;
    if (fseek(img, (long)(lba * ssize), SEEK_SET) || fread(buf, ssize, 1, img) != 1) return -1;
    return 0;
}

static int wr(void *dev, ofs_lba lba, const void *buf)
{
    (void)dev;
    if (fseek(img, (long)(lba * ssize), SEEK_SET) || fwrite(buf, ssize, 1, img) != 1) return -1;
    return 0;
}

static struct ofs_vol vol;
static ofs_u8 vbuf[OFS_VOL_BUF];
static unsigned char want[400000], got[400000];

static void fail(const char *what, int r)
{
    fprintf(stderr, "stream_test: %s: %d\n", what, r);
    exit(1);
}

static unsigned u16(const char *s, ofs_u16 *u)
{
    unsigned n = 0;
    while (s[n]) { u[n] = (ofs_u16)(unsigned char)s[n]; ++n; }
    return n;
}

/* the whole of node n must be want[0..size) */
static void same(const char *what, struct ofs_vol *v, struct ofs_node *n, unsigned long size)
{
    ofs_u32 done;
    int r;
    if (n->size != size) { fprintf(stderr, "stream_test: %s: size %lu, not %lu\n", what, (unsigned long)n->size, size); exit(1); }
    memset(got, 0xEE, sizeof(got));
    if ((r = ofs_read(v, n, 0, got, (ofs_u32)size, &done))) fail(what, r);
    if (done != size || memcmp(got, want, size)) { fprintf(stderr, "stream_test: %s: other bytes\n", what); exit(1); }
}

static void save(const char *dir, const char *name, unsigned long size)
{
    char path[512];
    FILE *f;
    sprintf(path, "%s/%s", dir, name);
    if (!(f = fopen(path, "wb")) || fwrite(want, 1, size, f) != size || fclose(f)) { perror(path); exit(1); }
}

int main(int argc, char **argv)
{
    struct ofs_host h;
    struct ofs_node root, s, s2;
    struct ofs_dirent a, d;
    ofs_u16 n16[64], s16[255];
    unsigned an, dn, sl, i;
    ofs_u32 pos = 0, done;
    unsigned long kept, asize;
    FILE *f;
    int r;
    if (argc < 5) { fputs("stream_test IMAGE SECTOR_SIZE KEPT OUTDIR\n", stderr); return 2; }
    ssize = (unsigned)atoi(argv[2]);
    for (i = 0; (1u << i) < ssize; ++i) ;
    if (!(img = fopen(argv[1], "r+b"))) { perror(argv[1]); return 1; }
    memset(&h, 0, sizeof(h));
    h.read = rd;
    h.write = wr;
    h.sshift = (ofs_u8)i;
    if ((r = ofs_mount(&vol, &h, NULL, 0, test_cp(850), vbuf))) fail("mount", r);
    if (!(vol.caps & OFS_CAP_WRITE)) fail("not writable", 0);
    ofs_root(&vol, &root);
    an = u16("A.TXT", n16);
    if ((r = ofs_lookup(&vol, &root, n16, an, &a))) fail("A.TXT", r);
    asize = (unsigned long)a.node.size;

    /* the stream ntfs-3g made: listed, read */
    if ((r = ofs_stream_next(&vol, &root, n16, an, &pos, s16, &sl))) fail("list", r);
    if (sl != 4 || s16[0] != 'k' || s16[3] != 't') fail("list: not kept", sl);
    if ((r = ofs_stream_next(&vol, &root, n16, an, &pos, s16, &sl)) != OFS_END) fail("list: more than kept", r);
    if (!(f = fopen(argv[3], "rb"))) { perror(argv[3]); return 1; }
    kept = (unsigned long)fread(want, 1, sizeof(want), f);
    fclose(f);
    if ((r = ofs_stream(&vol, &root, n16, an, s16, u16("kept", s16), 0, &s))) fail("open kept", r);
    same("kept", &vol, &s, kept);
    if ((r = ofs_stream(&vol, &root, n16, an, s16, u16("nosuch", s16), 0, &s)) != OFS_ENOATTR)
        fail("absent stream not ENOATTR", r);

    /* "neu": written in the record, grown out of it, cut back */
    if ((r = ofs_stream(&vol, &root, n16, an, s16, u16("neu", s16), 1, &s))) fail("create neu", r);
    for (i = 0; i < sizeof(want); ++i) want[i] = (unsigned char)(i * 7 + i / 251);
    if ((r = ofs_write(&vol, &s, 0, want, 100))) fail("write neu", r);
    same("neu 100", &vol, &s, 100);
    if ((r = ofs_write(&vol, &s, 100, want + 100, 300000 - 100))) fail("grow neu", r);
    same("neu 300000", &vol, &s, 300000);
    if ((r = ofs_resize(&vol, &s, 70000))) fail("cut neu", r);
    if ((r = ofs_stream(&vol, &root, n16, an, s16, u16("NEU", s16), 0, &s2))) fail("open NEU", r);
    same("NEU 70000", &vol, &s2, 70000);
    save(argv[4], "neu.bin", 70000);
    if ((r = ofs_stream(&vol, &root, n16, an, s16, u16("neu", s16), 1, &s2)) != OFS_EEXIST)
        fail("second neu not EEXIST", r);
    if ((r = ofs_stream(&vol, &root, n16, an, s16, u16("a:b", s16), 1, &s2)) != OFS_ENAME)
        fail("a:b not ENAME", r);

    /* "Klein": made and removed again */
    if ((r = ofs_stream(&vol, &root, n16, an, s16, u16("Klein", s16), 1, &s2))) fail("create Klein", r);
    if ((r = ofs_write(&vol, &s2, 0, "klein", 5))) fail("write Klein", r);
    if ((r = ofs_stream_remove(&vol, &root, n16, an, s16, u16("Klein", s16)))) fail("remove Klein", r);
    if ((r = ofs_stream(&vol, &root, n16, an, s16, u16("Klein", s16), 0, &s2)) != OFS_ENOATTR)
        fail("Klein still there", r);

    /* the listing: kept and neu, in the record's order */
    pos = 0;
    if ((r = ofs_stream_next(&vol, &root, n16, an, &pos, s16, &sl)) || sl != 4) fail("list 1", r);
    if ((r = ofs_stream_next(&vol, &root, n16, an, &pos, s16, &sl)) || sl != 3) fail("list 2", r);
    if ((r = ofs_stream_next(&vol, &root, n16, an, &pos, s16, &sl)) != OFS_END) fail("list 3", r);

    /* a directory's stream */
    dn = u16("D", n16);
    if ((r = ofs_create(&vol, &root, n16, dn, 1, &d))) fail("mkdir D", r);
    if ((r = ofs_stream(&vol, &root, n16, dn, s16, u16("zz", s16), 1, &s))) fail("create zz", r);
    memcpy(want, "Strom an einem Verzeichnis\r\n", 28);
    if ((r = ofs_write(&vol, &s, 0, want, 28))) fail("write zz", r);
    save(argv[4], "zz.bin", 28);

    /* A.TXT's own data untouched */
    an = u16("A.TXT", n16);
    if ((r = ofs_lookup(&vol, &root, n16, an, &a))) fail("A.TXT again", r);
    if ((unsigned long)a.node.size != asize) fail("A.TXT's size changed", (int)a.node.size);
    if ((r = ofs_read(&vol, &a.node, 0, got, (ofs_u32)asize, &done)) || done != asize) fail("A.TXT read", r);
    if ((r = ofs_sync(&vol))) fail("sync", r);
    fclose(img);
    printf("stream_test %u: kept %lu bytes read; neu, Klein, zz written; A.TXT %lu bytes kept\n", ssize, kept, asize);
    return 0;
}
