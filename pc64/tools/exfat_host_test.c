/* exfat_host_test.c - the exFAT driver on the host, against images made by
 * mkfs.exfat (EX-01..; S-FH's exFAT half in pc64/SPEC.md). Run by
 * tools/exfat_host_test.sh, which seeds the image through the Linux kernel's
 * own exFAT driver first and checks it with fsck.exfat and that driver after.
 *
 *   exfat_host_test IMAGE main|big
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include "exfat.h"
#include "blkdev.h"

static FILE *g_img;
static uno_bdev g_dev;
static int img_read(uno_bdev *d, unsigned long long lba, unsigned int n, void *buf)
{ (void)d; if (fseeko(g_img, (off_t)(lba * 512), SEEK_SET)) return 0; return fread(buf, 512, n, g_img) == n; }
static int img_write(uno_bdev *d, unsigned long long lba, unsigned int n, const void *buf)
{ (void)d; if (fseeko(g_img, (off_t)(lba * 512), SEEK_SET)) return 0; return fwrite(buf, 512, n, g_img) == n; }
void uno_blk_init(void) { }
int  uno_blk_count(void) { return 1; }
uno_bdev *uno_blk_get(int i) { return i == 0 ? &g_dev : 0; }
unsigned long long uno_time_wall_us(void) { return (unsigned long long)time(0) * 1000000ull; }

static int g_fail;
static void check(const char *id, int ok, const char *what)
{ printf("%-9s %s  %s\n", id, ok ? "PASS" : "FAIL", what); if (!ok) g_fail++; }
static unsigned char pat(unsigned long long o, int k) { return (unsigned char)((o * 2654435761u >> 13) + (unsigned)k * 97u); }
static void fill(unsigned char *b, unsigned long long off, long n, int k) { long i; for (i = 0; i < n; i++) b[i] = pat(off + (unsigned long long)i, k); }
static int same(const unsigned char *b, unsigned long long off, long n, int k) { long i; for (i = 0; i < n; i++) if (b[i] != pat(off + (unsigned long long)i, k)) return 0; return 1; }

static int phase_main(void)
{
    static unsigned char b[2 << 20];
    uno_exfat_file *f, *g, *r;
    uno_exfat_dir *d;
    uno_fat_dirent de;
    int n, seen = 0;
    long long f0, f1;

    /* EX-01: files the Linux driver wrote read back, long names and all */
    f = uno_exfat_open(0, "/Seeded Folder/hello world.txt", UNO_FO_READ);
    {   unsigned char t[64]; long got = f ? uno_exfat_pread(f, 0, t, sizeof t) : -1;
        check("EX-01", got == 12 && !memcmp(t, "hello exfat\n", 12), "read a file the Linux driver wrote"); }
    if (f) uno_exfat_close(f);
    /* EX-02: a fragmented file (a FAT chain, not NoFatChain) reads back whole */
    f = uno_exfat_open(0, "/frag.bin", UNO_FO_READ);
    {   long long sz = f ? uno_exfat_fsize(f) : -1; long got; int ok = sz == 3 * 65536;
        got = ok ? uno_exfat_pread(f, 0, b, (long)sz) : -1;
        if (ok) { long i; for (i = 0; i < got; i++) if (b[i] != (unsigned char)(i < 65536 ? 'a' : i < 131072 ? 'b' : 'c')) { ok = 0; break; } }
        check("EX-02", ok && got == sz, "a fragmented file follows its FAT chain"); }
    if (f) uno_exfat_close(f);
    /* EX-03: case-insensitive lookup through the up-case table */
    f = uno_exfat_open(0, "/SEEDED FOLDER/HELLO WORLD.TXT", UNO_FO_READ);
    check("EX-03", f != 0, "names compare through the up-case table");
    if (f) uno_exfat_close(f);

    /* EX-04: create a long-named file, write in pieces, read back */
    f = uno_exfat_open(0, "/Seeded Folder/a brand new file with a long name.dat", UNO_FO_RDWR | UNO_FO_CREATE);
    fill(b, 0, 1 << 20, 1);
    n = f && uno_exfat_pwrite(f, 0, b, 300000) == 300000;
    n &= f && uno_exfat_pwrite(f, 300000, b + 300000, (1 << 20) - 300000) == (1 << 20) - 300000;
    memset(b, 0, 1 << 20);
    n &= f && uno_exfat_pread(f, 0, b, 1 << 20) == (1 << 20) && same(b, 0, 1 << 20, 1);
    check("EX-04", n, "create, write in pieces, read back");
    /* EX-05: a hole reads as zeros; truncate shrinks */
    {   unsigned char z[4096]; int k, zero = 1;
        n = f && uno_exfat_pwrite(f, (1 << 20) + 50000, "end", 3) == 3;
        n &= uno_exfat_pread(f, 1 << 20, z, 4096) == 4096;
        for (k = 0; k < 4096; k++) if (z[k]) zero = 0;
        n &= zero && uno_exfat_ftruncate(f, 200000) && uno_exfat_fsize(f) == 200000;
        check("EX-05", n, "a hole reads as zeros; truncate shrinks"); }
    if (f) uno_exfat_close(f);
    /* EX-06: replace while open: the reader keeps the old bytes */
    f = uno_exfat_open(0, "/target.txt", UNO_FO_RDWR | UNO_FO_CREATE);
    fill(b, 0, 150000, 2);
    n = f && uno_exfat_pwrite(f, 0, b, 150000) == 150000;
    if (f) uno_exfat_close(f);
    r = uno_exfat_open(0, "/target.txt", UNO_FO_READ);
    g = uno_exfat_open(0, "/target.txt.tmp", UNO_FO_RDWR | UNO_FO_CREATE | UNO_FO_TEMP);
    n &= g && uno_exfat_pwrite(g, 0, "new contents\n", 13) == 13 && uno_exfat_fsync(g);
    f0 = uno_exfat_free_bytes(0);
    n &= uno_exfat_replace(0, "/target.txt.tmp", "/target.txt");
    if (g) uno_exfat_close(g);
    memset(b, 0, 150000);
    n &= r && uno_exfat_pread(r, 0, b, 150000) == 150000 && same(b, 0, 150000, 2);
    f1 = uno_exfat_free_bytes(0);
    if (r) uno_exfat_close(r);
    n &= f1 == f0 && uno_exfat_free_bytes(0) > f1;
    f = uno_exfat_open(0, "/target.txt", UNO_FO_READ);
    n &= f && uno_exfat_fsize(f) == 13;
    if (f) uno_exfat_close(f);
    check("EX-06", n, "replace while open; the old chain is freed at the last close");
    /* EX-07: remove, mkdir, a file in the new folder */
    n = uno_exfat_mkdir(0, "/New Folder");
    f = uno_exfat_open(0, "/New Folder/inside.txt", UNO_FO_RDWR | UNO_FO_CREATE);
    n &= f && uno_exfat_pwrite(f, 0, "inside\n", 7) == 7;
    if (f) uno_exfat_close(f);
    f = uno_exfat_open(0, "/gone.txt", UNO_FO_RDWR | UNO_FO_CREATE);
    n &= f != 0; if (f) uno_exfat_close(f);
    n &= uno_exfat_remove(0, "/gone.txt") && !uno_exfat_open(0, "/gone.txt", UNO_FO_READ);
    check("EX-07", n, "mkdir, create inside it, remove");
    /* EX-08: a folder that has to grow: 300 long-named files */
    {   int k; char nm[96]; n = 1;
        for (k = 0; k < 300 && n; k++) {
            snprintf(nm, sizeof nm, "/New Folder/many files with long names number %04d.txt", k);
            f = uno_exfat_open(0, nm, UNO_FO_RDWR | UNO_FO_CREATE);
            n = f && uno_exfat_pwrite(f, 0, nm, (long)strlen(nm)) == (long)strlen(nm);
            if (f) uno_exfat_close(f);
        }
        d = uno_exfat_opendir(0, "/New Folder");
        k = 0;
        while (d && uno_exfat_readdir(d, &de)) k++;
        if (d) uno_exfat_closedir(d);
        check("EX-08", n && k == 301, "a folder grows past its first cluster (301 entries)"); }
    /* EX-09: readdir at the root sees the seeded folder */
    d = uno_exfat_opendir(0, "");
    while (d && uno_exfat_readdir(d, &de)) if (!strcmp(de.name, "Seeded Folder") && de.is_dir) seen = 1;
    if (d) uno_exfat_closedir(d);
    check("EX-09", seen, "readdir lists long names and folders");
    /* EX-10: growing a contiguous file past an allocated neighbour converts it
     * to a FAT chain, and its bytes survive */
    f = uno_exfat_open(0, "/grow.bin", UNO_FO_RDWR | UNO_FO_CREATE);
    g = uno_exfat_open(0, "/neighbour.bin", UNO_FO_RDWR | UNO_FO_CREATE);
    fill(b, 0, 70000, 3);
    n = f && g && uno_exfat_pwrite(f, 0, b, 70000) == 70000 && uno_exfat_pwrite(g, 0, b, 70000) == 70000;
    fill(b, 70000, 500000, 3);
    n &= uno_exfat_pwrite(f, 70000, b, 500000) == 500000;
    memset(b, 0, 570000);
    n &= uno_exfat_pread(f, 0, b, 570000) == 570000 && same(b, 0, 570000, 3);
    if (f) uno_exfat_close(f);
    if (g) uno_exfat_close(g);
    check("EX-10", n, "a contiguous file that cannot stay contiguous becomes a chain");
    return 0;
}

static int phase_big(void)
{
    static unsigned char b[1 << 16];
    uno_exfat_file *f = uno_exfat_open(0, "/huge file.bin", UNO_FO_RDWR | UNO_FO_CREATE);
    unsigned long long at = 0x120000000ull;            /* 4.5 GiB */
    int n;
    fill(b, at, sizeof b, 9);
    n = f && uno_exfat_pwrite(f, at, b, sizeof b) == (long)sizeof b;
    memset(b, 0, sizeof b);
    n &= f && uno_exfat_pread(f, at, b, sizeof b) == (long)sizeof b && same(b, at, sizeof b, 9);
    n &= f && uno_exfat_fsize(f) == (long long)(at + sizeof b);
    check("EX-20", n, "write and read back at 4.5 GiB (past FAT32's limit)");
    if (f) uno_exfat_close(f);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 3) { fprintf(stderr, "usage: exfat_host_test IMAGE main|big\n"); return 2; }
    g_img = fopen(argv[1], "r+b");
    if (!g_img) { perror(argv[1]); return 2; }
    fseeko(g_img, 0, SEEK_END);
    g_dev.sectors = (unsigned long long)ftello(g_img) / 512;
    strcpy(g_dev.name, "img"); g_dev.pci_dev = g_dev.pci_fn = -1;
    g_dev.read = img_read; g_dev.write = img_write;
    uno_exfat_init();
    if (uno_exfat_volumes() != 1) { printf("no exFAT volume on %s\n", argv[1]); return 1; }
    if (!strcmp(argv[2], "main")) phase_main(); else phase_big();
    fclose(g_img);
    printf("%d failed\n", g_fail);
    return g_fail ? 1 : 0;
}
