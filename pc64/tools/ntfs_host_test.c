/* ntfs_host_test.c - the read-only NTFS driver on the host, against an image
 * made by mkntfs and filled by ntfs-3g (tools/ntfs_host_test.sh).
 *   ntfs_host_test IMAGE
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "ntfs.h"
#include "blkdev.h"

static FILE *g_img;
static uno_bdev g_dev;
static int img_read(uno_bdev *d, unsigned long long lba, unsigned int n, void *buf)
{ (void)d; if (fseeko(g_img, (off_t)(lba * 512), SEEK_SET)) return 0; return fread(buf, 512, n, g_img) == n; }
void uno_blk_init(void) { }
int  uno_blk_count(void) { return 1; }
uno_bdev *uno_blk_get(int i) { return i == 0 ? &g_dev : 0; }

static int g_fail;
static void check(const char *id, int ok, const char *what)
{ printf("%-9s %s  %s\n", id, ok ? "PASS" : "FAIL", what); if (!ok) g_fail++; }

int main(int argc, char **argv)
{
    static unsigned char b[1 << 20];
    uno_ntfs_file *f;
    uno_ntfs_dir *d;
    uno_fat_dirent de;
    int n, k;
    if (argc != 2) return 2;
    g_img = fopen(argv[1], "rb");
    if (!g_img) { perror(argv[1]); return 2; }
    fseeko(g_img, 0, SEEK_END);
    g_dev.sectors = (unsigned long long)ftello(g_img) / 512;
    strcpy(g_dev.name, "img"); g_dev.pci_dev = g_dev.pci_fn = -1;
    g_dev.read = img_read;
    uno_ntfs_init();
    check("NT-01", uno_ntfs_volumes() == 1 && !strcmp(uno_ntfs_label(0), "NTTEST"), "mounts, label read from $Volume");

    f = uno_ntfs_open(0, "/tiny.txt");                         /* resident $DATA */
    n = f && uno_ntfs_fsize(f) == 6 && uno_ntfs_pread(f, 0, b, 64) == 6 && !memcmp(b, "tiny!\n", 6);
    check("NT-02", n, "a small file held inside its MFT record");
    uno_ntfs_close(f);

    f = uno_ntfs_open(0, "/Docs Folder/Café Résumé.txt");     /* non-ASCII long name */
    n = f && uno_ntfs_pread(f, 0, b, 64) == 13 && !memcmp(b, "accent names\n", 13);
    check("NT-03", n, "a non-ASCII long name in a folder");
    uno_ntfs_close(f);
    f = uno_ntfs_open(0, "/docs folder/CAFÉ RÉSUMÉ.TXT");
    check("NT-04", f != 0, "names compare without case");
    uno_ntfs_close(f);

    f = uno_ntfs_open(0, "/frag.bin");                         /* interleaved: several runs */
    n = f && uno_ntfs_fsize(f) == 3 * 262144;
    for (k = 0; n && k < 3; k++) {
        long i;
        n = uno_ntfs_pread(f, (unsigned long long)k * 262144, b, 262144) == 262144;
        for (i = 0; n && i < 262144; i++) if (b[i] != (unsigned char)('a' + k)) n = 0;
    }
    check("NT-05", n, "a fragmented file follows its run list");
    uno_ntfs_close(f);

    f = uno_ntfs_open(0, "/sparse big.bin");                  /* 5 GiB, sparse but the end */
    n = f && uno_ntfs_fsize(f) == 5368709120ll + 6;
    n = n && uno_ntfs_pread(f, 1ull << 30, b, 4096) == 4096;
    for (k = 0; n && k < 4096; k++) if (b[k]) n = 0;
    n = n && uno_ntfs_pread(f, 5368709120ull, b, 16) == 6 && !memcmp(b, "ending", 6);
    check("NT-06", n, "a sparse 5 GiB file: holes read as zeros, the tail at 5 GiB");
    uno_ntfs_close(f);

    {   /* a folder big enough to need index blocks and a bitmap */
        int seen = 0, hit = 0;
        d = uno_ntfs_opendir(0, "/Many");
        while (d && uno_ntfs_readdir(d, &de)) { seen++; if (!strcmp(de.name, "file number 0399 with a long name.txt") && de.size == 4) hit = 1; }
        uno_ntfs_closedir(d);
        f = uno_ntfs_open(0, "/Many/file number 0123 with a long name.txt");
        n = f && uno_ntfs_pread(f, 0, b, 16) == 4 && !memcmp(b, "0123", 4);
        uno_ntfs_close(f);
        check("NT-07", seen == 400 && hit && n, "400 entries across index blocks; lookup through them");
    }
    {
        int dirs = 0, meta = 0;
        d = uno_ntfs_opendir(0, "");
        while (d && uno_ntfs_readdir(d, &de)) { if (de.is_dir && !strcmp(de.name, "Docs Folder")) dirs = 1; if (de.name[0] == '$') meta = 1; }
        uno_ntfs_closedir(d);
        check("NT-08", dirs && !meta, "the root lists folders, hides the metadata files");
    }
    {   /* NT-10: 800 fragments: the run list lives in extension records */
        static unsigned char big[800 * 4096];
        long i;
        f = uno_ntfs_open(0, "/frag800.bin");
        n = f && uno_ntfs_fsize(f) == 800 * 4096 && uno_ntfs_pread(f, 0, big, 800 * 4096) == 800 * 4096;
        for (i = 0; n && i < 800 * 4096; i++) if (big[i] != (unsigned char)((i / 4096) & 0xFF)) n = 0;
        uno_ntfs_close(f);
        check("NT-10", n, "a file in 800 fragments (its attributes span MFT records)");
    }
    check("NT-09", uno_ntfs_open(0, "/Many") == 0 && uno_ntfs_open(0, "/nope.txt") == 0, "a folder or a missing name does not open as a file");
    fclose(g_img);
    printf("%d failed\n", g_fail);
    return g_fail ? 1 : 0;
}
