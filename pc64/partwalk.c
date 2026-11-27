/* ===========================================================================
 * partwalk.c - visit every partition on a block device (partwalk.h).
 *
 * GPT first (a protective MBR entry of type 0xEE and "EFI PART" at LBA 1),
 * then the four MBR primaries, then the whole disk as a superfloppy. The
 * callback says whether it took the partition. fat.c has its own copy of
 * this walk, older and FAT-specific; the exFAT and NTFS drivers share this
 * one. The same clamps as fat.c's: a crafted table cannot drive billions of
 * reads.
 * ======================================================================== */
#include "partwalk.h"
#include "blkdev.h"
#include <string.h>
#include <stdint.h>

static uint32_t pw32(const uint8_t *p)
{ return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

int uno_part_walk(struct uno_bdev *dev, uno_part_fn fn, void *ctx)
{
    uint8_t sec[512], gh[512], tbl[512];
    int took = 0, i;
    if (!dev || !dev->read(dev, 0, 1, sec)) return 0;
    if (sec[450] == 0xEE && dev->read(dev, 1, 1, gh) && memcmp(gh, "EFI PART", 8) == 0) {
        uint64_t elba = ((uint64_t)pw32(gh + 76) << 32) | pw32(gh + 72);
        uint32_t num = pw32(gh + 80), esz = pw32(gh + 84), e;
        static const uint8_t zero[16] = { 0 };
        if (num > 512) num = 512;
        if (esz < 128 || esz > 4096 || (esz & 7)) return 0;
        for (e = 0; e < num; e++) {
            uint64_t eb = (uint64_t)e * esz;
            uint32_t off = (uint32_t)(eb % 512);
            uint64_t first, last;
            if (!dev->read(dev, elba + eb / 512, 1, tbl)) break;
            if (memcmp(tbl + off, zero, 16) == 0) continue;
            first = ((uint64_t)pw32(tbl + off + 36) << 32) | pw32(tbl + off + 32);
            last  = ((uint64_t)pw32(tbl + off + 44) << 32) | pw32(tbl + off + 40);
            if (last < first || first >= dev->sectors) continue;
            took += fn(dev, first, last - first + 1, ctx);
        }
        return took;
    }
    for (i = 0; i < 4; i++) {
        const uint8_t *p = sec + 446 + i * 16;
        uint32_t lba = pw32(p + 8), n = pw32(p + 12);
        if (!p[4] || !lba || lba >= dev->sectors) continue;
        took += fn(dev, lba, n, ctx);
    }
    if (took) return took;
    return fn(dev, 0, dev->sectors, ctx);              /* superfloppy */
}
