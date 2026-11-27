/* fat_host_test.c - the native FAT driver's file handles, on the host, against
 * real FAT32 images (fat.h "Files by handle"; S-FH in pc64/SPEC.md).
 *
 * Built and run by tools/fat_host_test.sh, which makes the images with
 * mkfs.vfat, seeds long-named files with mtools, runs this, and then checks
 * the images with fsck.vfat and reads the results back with mtools: the
 * driver's own reads are not trusted to grade its own writes.
 *
 *   fat_host_test IMAGE PHASE
 *
 * PHASE "main" runs the contracts; "big" writes past 2 GiB. Each check prints
 * one line; exit 1 if any failed. fat.c is compiled unchanged (no UNO_UUI, so
 * the task-yield arm is out, as in the legacy core).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "fat.h"
#include "blkdev.h"
#include "pc64_pci.h"

/* ---- the platform fat.c links against: one file-backed disk ---------------- */
static FILE *g_img;
static uno_bdev g_dev;
static long g_reads, g_writes;

static int img_read(uno_bdev *d, unsigned long long lba, unsigned int n, void *buf)
{
    (void)d; g_reads++;
    if (fseeko(g_img, (off_t)(lba * 512), SEEK_SET)) return 0;
    return fread(buf, 512, n, g_img) == n;
}
static int img_write(uno_bdev *d, unsigned long long lba, unsigned int n, const void *buf)
{
    (void)d; g_writes++;
    if (fseeko(g_img, (off_t)(lba * 512), SEEK_SET)) return 0;
    return fwrite(buf, 512, n, g_img) == n;
}
void uno_blk_init(void) { }
int  uno_blk_count(void) { return 1; }
uno_bdev *uno_blk_get(int i) { return i == 0 ? &g_dev : 0; }
int  pci_find_class(unsigned char c, unsigned char s, pci_dev *o) { (void)c; (void)s; (void)o; return 0; }
int  uno_usbboot_native_ok(void) { return 0; }

/* ---- reporting --------------------------------------------------------------- */
static int g_fail;
static void check(const char *id, int ok, const char *what)
{
    printf("%-9s %s  %s\n", id, ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

/* a deterministic byte pattern: byte at absolute offset o of stream k */
static unsigned char pat(unsigned long long o, int k) { return (unsigned char)((o * 2654435761u >> 13) + (unsigned)k * 97u); }
static void fill(unsigned char *b, unsigned long long off, long n, int k)
{ long i; for (i = 0; i < n; i++) b[i] = pat(off + (unsigned long long)i, k); }
static int same(const unsigned char *b, unsigned long long off, long n, int k)
{ long i; for (i = 0; i < n; i++) if (b[i] != pat(off + (unsigned long long)i, k)) return 0; return 1; }

static int read_all_ok(uno_fat_file *f, unsigned long long size, int k)
{
    static unsigned char b[1 << 20];
    unsigned long long o = 0;
    while (o < size) {
        long want = size - o > sizeof b ? (long)sizeof b : (long)(size - o);
        long got = uno_fat_pread(f, o, b, want);
        if (got != want || !same(b, o, got, k)) return 0;
        o += (unsigned long long)got;
    }
    return 1;
}

static int phase_main(void)
{
    static unsigned char b[3 << 20];
    uno_fat_file *f, *g, *r;
    uno_fat_dir *d;
    uno_fat_dirent de;
    long long free0, free1;
    int n, saw_long = 0, saw_dir = 0;

    /* FH-01: create, write in pieces at increasing offsets, size follows */
    f = uno_fat_open(0, "\\DATA.BIN", UNO_FO_RDWR | UNO_FO_CREATE);
    check("FH-01", f != 0, "create a new 8.3 file through a handle");
    if (!f) return 1;
    fill(b, 0, 100000, 1);
    n = uno_fat_pwrite(f, 0, b, 100000) == 100000;
    fill(b, 100000, 3 << 20, 1);
    n &= uno_fat_pwrite(f, 100000, b, 3 << 20) == (3 << 20);
    check("FH-02", n && uno_fat_fsize(f) == 100000 + (3 << 20), "sequential writes grow the file");

    /* FH-03: overwrite in the middle, unaligned, across a cluster boundary */
    fill(b, 0, 777, 2);
    n = uno_fat_pwrite(f, 4093, b, 777) == 777;
    {   unsigned char t[800];
        n &= uno_fat_pread(f, 4093, t, 777) == 777 && same(t, 0, 777, 2);
        n &= uno_fat_pread(f, 4092, t, 1) == 1 && t[0] == pat(4092, 1);
        n &= uno_fat_pread(f, 4093 + 777, t, 1) == 1 && t[0] == pat(4093 + 777, 1); }
    check("FH-03", n, "an unaligned overwrite changes exactly those bytes");

    /* FH-04: a write past the end leaves a hole that reads as zeros */
    {   unsigned long long end = (unsigned long long)uno_fat_fsize(f), at = end + 70000;
        unsigned char t[70000]; long i; int z = 1;
        fill(b, 0, 5000, 3);
        n = uno_fat_pwrite(f, at, b, 5000) == 5000;
        n &= uno_fat_pread(f, end, t, 70000) == 70000;
        for (i = 0; i < 70000; i++) if (t[i]) z = 0;
        check("FH-04", n && z && uno_fat_fsize(f) == (long long)(at + 5000), "a gap written past the end reads as zeros"); }

    /* FH-05: truncate down, then the tail is gone and the head is intact */
    n = uno_fat_ftruncate(f, 1000000) && uno_fat_fsize(f) == 1000000;
    {   unsigned char t[16];
        n &= uno_fat_pread(f, 999990, t, 16) == 10;
        n &= uno_fat_pread(f, 1000000, t, 16) == 0; }
    check("FH-05", n, "truncate shrinks; reads stop at the new end");

    /* FH-06: a second handle on the same file sees the first one's writes */
    g = uno_fat_open(0, "data.bin", UNO_FO_READ);
    {   unsigned char t[64];
        fill(b, 0, 64, 4);
        n = g && uno_fat_pwrite(f, 500000, b, 64) == 64;
        n &= g && uno_fat_pread(g, 500000, t, 64) == 64 && same(t, 0, 64, 4);
        n &= g && uno_fat_fsize(g) == 1000000; }
    check("FH-06", n, "two handles on one file agree (case-insensitive name)");
    uno_fat_close(g);
    uno_fat_close(f);

    /* FH-07: replace while the old file is open: the open handle keeps the old
     * bytes, the path names the new ones, and the old chain is freed only at
     * the last close. */
    f = uno_fat_open(0, "\\OLD.TXT", UNO_FO_RDWR | UNO_FO_CREATE);
    fill(b, 0, 300000, 5);
    n = f && uno_fat_pwrite(f, 0, b, 300000) == 300000;
    if (f) uno_fat_close(f);
    r = uno_fat_open(0, "\\OLD.TXT", UNO_FO_READ);              /* the reader */
    g = uno_fat_open(0, "\\NEW.TMP", UNO_FO_RDWR | UNO_FO_CREATE | UNO_FO_TEMP);
    fill(b, 0, 200000, 6);
    n &= r && g && uno_fat_pwrite(g, 0, b, 200000) == 200000;
    n &= g && uno_fat_fsync(g);
    free0 = uno_fat_free_bytes(0);
    n &= uno_fat_replace(0, "\\NEW.TMP", "\\OLD.TXT");
    uno_fat_close(g);                       /* no longer temp: must survive */
    n &= r && read_all_ok(r, 300000, 5) && uno_fat_fsize(r) == 300000;
    free1 = uno_fat_free_bytes(0);
    n &= free1 == free0;                    /* old chain still held by r     */
    uno_fat_close(r);
    n &= uno_fat_free_bytes(0) > free1;     /* ...and freed at its close     */
    f = uno_fat_open(0, "\\OLD.TXT", UNO_FO_READ);
    n &= f && uno_fat_fsize(f) == 200000 && read_all_ok(f, 200000, 6);
    if (f) uno_fat_close(f);
    f = uno_fat_open(0, "\\NEW.TMP", UNO_FO_READ);
    n &= f == 0;
    if (f) uno_fat_close(f);
    check("FH-07", n, "replace while open: old bytes stay readable, freed at last close");

    /* FH-08: delete-on-close */
    f = uno_fat_open(0, "\\SCRATCH.TMP", UNO_FO_RDWR | UNO_FO_CREATE | UNO_FO_TEMP);
    n = f && uno_fat_pwrite(f, 0, b, 50000) == 50000;
    if (f) uno_fat_close(f);
    f = uno_fat_open(0, "\\SCRATCH.TMP", UNO_FO_READ);
    check("FH-08", n && f == 0, "a TEMP file is gone after its last close");
    if (f) uno_fat_close(f);

    /* FH-09: remove while open: reads go on, the name is gone */
    f = uno_fat_open(0, "\\GONE.BIN", UNO_FO_RDWR | UNO_FO_CREATE);
    fill(b, 0, 40000, 7);
    n = f && uno_fat_pwrite(f, 0, b, 40000) == 40000 && uno_fat_fsync(f);
    n &= uno_fat_remove(0, "\\GONE.BIN");
    g = uno_fat_open(0, "\\GONE.BIN", UNO_FO_READ);
    n &= g == 0;
    n &= f && read_all_ok(f, 40000, 7);
    if (f) uno_fat_close(f);
    check("FH-09", n, "remove while open: the handle reads on, the path is gone");

    /* FH-10: long names (seeded by mtools): open by long name, any case, in a
     * long-named directory; replace keeps the target's long name */
    f = uno_fat_open(0, "\\Long Folder Name\\access.log.2026-11-27", UNO_FO_READ);
    {   unsigned char t[64]; long got = f ? uno_fat_pread(f, 0, t, 64) : -1;
        n = got == 22 && memcmp(t, "long-named file body\r\n", 22) == 0; }
    if (f) uno_fat_close(f);
    f = uno_fat_open(0, "\\LONG FOLDER NAME\\ACCESS.LOG.2026-11-27", UNO_FO_READ);
    n &= f != 0;
    if (f) uno_fat_close(f);
    g = uno_fat_open(0, "\\Long Folder Name\\EDIT.TMP", UNO_FO_RDWR | UNO_FO_CREATE | UNO_FO_TEMP);
    n &= g && uno_fat_pwrite(g, 0, "replaced through a handle\n", 26) == 26;
    n &= uno_fat_replace(0, "\\Long Folder Name\\EDIT.TMP", "\\Long Folder Name\\access.log.2026-11-27");
    if (g) uno_fat_close(g);
    check("FH-10", n, "long names resolve case-folded; replace onto a long-named file");

    /* FH-11: a long name is CREATED as given (an LFN run and a NAME~N alias),
     * reopens by its long name in any case, and a second similar name gets
     * its own alias; mtools reads them back in FH-35 */
    f = uno_fat_open(0, "\\brand new long name.txt", UNO_FO_RDWR | UNO_FO_CREATE);
    n = f && uno_fat_pwrite(f, 0, "long body\n", 10) == 10;
    if (f) uno_fat_close(f);
    g = uno_fat_open(0, "\\brand new long name (2).txt", UNO_FO_RDWR | UNO_FO_CREATE);
    n &= g && uno_fat_pwrite(g, 0, "second\n", 7) == 7;
    if (g) uno_fat_close(g);
    f = uno_fat_open(0, "\\BRAND NEW LONG NAME.TXT", UNO_FO_READ);
    n &= f && uno_fat_fsize(f) == 10;
    if (f) uno_fat_close(f);
    f = uno_fat_open(0, "\\Mixed.Txt", UNO_FO_RDWR | UNO_FO_CREATE);   /* 8.3 but mixed case */
    n &= f != 0;
    if (f) uno_fat_close(f);
    f = uno_fat_open(0, "\\lower.txt", UNO_FO_RDWR | UNO_FO_CREATE);   /* 8.3, NT case bits */
    n &= f != 0;
    if (f) uno_fat_close(f);
    g = uno_fat_open(0, "\\MOVEME.TMP", UNO_FO_RDWR | UNO_FO_CREATE);
    n &= g && uno_fat_pwrite(g, 0, "moved\n", 6) == 6;
    if (g) uno_fat_close(g);
    n &= uno_fat_replace(0, "\\MOVEME.TMP", "\\Long Folder Name\\moved under a long name.log");
    check("FH-11", n, "long names are created as given, with distinct aliases");

    /* FH-12: the directory iterator gives long names, sizes and dirs */
    d = uno_fat_opendir(0, "");
    while (d && uno_fat_readdir(d, &de)) {
        if (!strcmp(de.name, "Long Folder Name") && de.is_dir) saw_dir = 1;
    }
    if (d) uno_fat_closedir(d);
    d = uno_fat_opendir(0, "\\long folder name");
    while (d && uno_fat_readdir(d, &de))
        if (!strcmp(de.name, "access.log.2026-11-27") && de.size == 26 && de.mtime > 1500000000u) saw_long = 1;
    if (d) uno_fat_closedir(d);
    check("FH-12", saw_dir && saw_long, "readdir: long names, sizes, times");

    /* FH-13: a write on a read handle is refused */
    f = uno_fat_open(0, "\\OLD.TXT", UNO_FO_READ);
    check("FH-13", f && uno_fat_pwrite(f, 0, "x", 1) == -1, "a read handle cannot write");
    if (f) uno_fat_close(f);

    /* FH-14: the old whole-file write over an open file: the handle keeps the
     * old contents (it used to free the chain under any reader) */
    r = uno_fat_open(0, "\\OLD.TXT", UNO_FO_READ);
    n = r && uno_fat_write(0, "\\OLD.TXT", (const unsigned char *)"short\n", 6);
    n &= r && read_all_ok(r, 200000, 6);
    if (r) uno_fat_close(r);
    f = uno_fat_open(0, "\\OLD.TXT", UNO_FO_READ);
    n &= f && uno_fat_fsize(f) == 6;
    if (f) uno_fat_close(f);
    check("FH-14", n, "uno_fat_write over an open file leaves that handle its bytes");

    /* FH-15: free-space accounting matches a fresh scan */
    {   long long kept = uno_fat_free_bytes(0);
        uno_fat_remount();
        check("FH-15", kept == uno_fat_free_bytes(0), "free bytes kept current = a fresh count"); }

    /* FH-16: a seek near the end of a 3 MB file costs a handful of FAT reads,
     * not a walk from the start (the cluster map) */
    f = uno_fat_open(0, "\\DATA.BIN", UNO_FO_READ);
    {   unsigned char t[8]; long before;
        uno_fat_pread(f, 999000, t, 8);              /* builds the map once   */
        uno_fat_pread(f, 10, t, 8);
        before = g_reads;
        uno_fat_pread(f, 998000, t, 8);
        check("FH-16", f && g_reads - before <= 70, "a far seek walks at most one map step"); }
    if (f) uno_fat_close(f);
    return 0;
}

static int phase_big(void)
{
    /* FH-20: offsets past 2 GiB (the old API's long stopped there) */
    static unsigned char b[1 << 16];
    uno_fat_file *f = uno_fat_open(0, "\\BIG.BIN", UNO_FO_RDWR | UNO_FO_CREATE);
    unsigned long long at = 0x90000000ull;           /* 2.25 GiB */
    int n;
    fill(b, at, sizeof b, 9);
    n = f && uno_fat_pwrite(f, at, b, sizeof b) == (long)sizeof b;
    memset(b, 0xAA, sizeof b);
    n &= f && uno_fat_pread(f, at, b, sizeof b) == (long)sizeof b && same(b, at, sizeof b, 9);
    n &= f && uno_fat_fsize(f) == (long long)(at + sizeof b);
    check("FH-20", n, "write and read back at 2.25 GiB");
    /* FH-21: FAT32's ceiling: a write ending past 4 GiB - 1 fails cleanly */
    check("FH-21", f && uno_fat_pwrite(f, 0xFFFFFFF0ull, b, 32) == -1, "a write past 4 GiB - 1 is refused");
    if (f) uno_fat_close(f);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 3) { fprintf(stderr, "usage: fat_host_test IMAGE main|big\n"); return 2; }
    g_img = fopen(argv[1], "r+b");
    if (!g_img) { perror(argv[1]); return 2; }
    fseeko(g_img, 0, SEEK_END);
    g_dev.sectors = (unsigned long long)ftello(g_img) / 512;
    strcpy(g_dev.name, "img");
    g_dev.pci_dev = g_dev.pci_fn = -1;
    g_dev.read = img_read; g_dev.write = img_write;
    uno_fat_init();
    if (uno_fat_volumes() != 1) { printf("no FAT volume on %s\n", argv[1]); return 1; }
    if (!strcmp(argv[2], "main")) phase_main(); else phase_big();
    uno_fat_sync();
    fclose(g_img);
    printf("%d failed\n", g_fail);
    return g_fail ? 1 : 0;
}
