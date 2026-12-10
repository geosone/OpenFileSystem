/* The NTFS formatting on the host, as OFORMAT /FS:NTFS does it:
   ntfmt_test IMAGE [CLUSTER [LABEL [BAD...]]]
   formats the whole image file; CLUSTER in bytes (0: by size), LABEL in
   ASCII ("" none), BAD: bad cluster numbers, ascending.  In the
   environment: SECTOR=4096 (512 to 4096) sectors of that size, HIDDEN,
   HEADS and SPT for the boot sector, BUF the buffer in sectors. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ofs/ntfs_format.h"

#define MAXBAD 4096

static FILE *image;
static unsigned bps = 512;

static int img_write(void *dev, ofs_lba lba, unsigned count, const void *buf)
{
    (void)dev;
    if (fseek(image, (long)lba * (long)bps, SEEK_SET)) return -1;
    return fwrite(buf, bps, count, image) == count ? 0 : -1;
}

static unsigned long env(const char *name, unsigned long def)
{
    const char *s = getenv(name);
    return s ? strtoul(s, NULL, 0) : def;
}

int main(int argc, char **argv)
{
    static ofs_u8 buf[256 * 4096];
    static ofs_u32 bad[MAXBAD];
    struct ofs_ntfmt f;
    unsigned nbad = 0, i, nbuf;
    int r;
    if (argc < 2) { fputs("ntfmt_test IMAGE [CLUSTER [LABEL [BAD...]]]\n", stderr); return 2; }
    image = fopen(argv[1], "r+b");
    if (!image) { perror(argv[1]); return 2; }
    memset(&f, 0, sizeof(f));
    bps = (unsigned)env("SECTOR", 512);
    for (f.sshift = 9; f.sshift < 12 && (1U << f.sshift) < bps; ++f.sshift) ;
    if ((1U << f.sshift) != bps) { fputs("SECTOR: 512, 1024, 2048 or 4096\n", stderr); return 2; }
    fseek(image, 0, SEEK_END);
    f.sectors = (ofs_lba)(ftell(image) / (long)bps);
    f.hidden = env("HIDDEN", 0);
    f.heads = (ofs_u16)env("HEADS", 0);
    f.spt = (ofs_u16)env("SPT", 0);
    f.cluster = argc > 2 ? strtoul(argv[2], NULL, 0) : 0;
    f.serial = 0x0123456789ABCDEFULL;
    f.time = 0x01DB000000000000ULL;
    if (argc > 3) for (; argv[3][f.label_len] && f.label_len < OFS_NTFMT_LABEL; ++f.label_len) f.label[f.label_len] = (ofs_u8)argv[3][f.label_len];
    for (i = 4; i < (unsigned)argc && nbad < MAXBAD; ++i) bad[nbad++] = strtoul(argv[i], NULL, 0);
    if (ofs_ntfmt_layout(&f)) { puts("no NTFS layout for this size"); return 1; }
    printf("%lu sectors: %lu clusters of %lu bytes, MFT at %lu (%lu records), mirror at %lu, log at %lu (%lu)\n",
           (unsigned long)f.sectors, (unsigned long)f.clusters, (unsigned long)bps << f.cshift,
           (unsigned long)f.mft_lcn, (unsigned long)f.mft_recs, (unsigned long)f.mirr_lcn,
           (unsigned long)f.log_lcn, (unsigned long)f.log_len);
    nbuf = (unsigned)env("BUF", sizeof buf / bps);
    r = ofs_ntfmt_write(&f, img_write, 0, bad, nbad, buf, nbuf);
    if (r) { printf(r == -2 ? "no room for the system files\n" : r == -3 ? "buffer too small\n" : "write error\n"); return 1; }
    return fclose(image) ? 1 : 0;
}
