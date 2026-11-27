/* ===========================================================================
 * UnoDOS/pc64 - native FAT16/32 driver (read + write) over the block layer.
 *
 * No firmware FAT code in the path: this reads/writes raw sectors through
 * uno_blk (native AHCI, or firmware-Block-IO sectors for disks with no native
 * driver) and implements FAT itself.  Partition discovery per disk: GPT, then
 * MBR, then a superfloppy (BPB at LBA 0) probe.  Every FAT16/32 partition is
 * mounted - an ESP and a plain basic-data FAT32 are treated identically, which
 * is what lets the OS run from any FAT32 volume, not just "the ESP".
 *
 * 8.3 short names only (the whole OS uses them); backslash subdir paths.  A
 * one-sector LRU-ish cache keeps directory/FAT walks cheap.  Sizes are bounded
 * for a freestanding kernel: files up to a few MB, clusters walked with a
 * loop guard so a cross-linked chain can't spin forever.
 * ======================================================================== */
#include "fat.h"
#include "blkdev.h"
#include "pc64_pci.h"       /* uno_fat_native_eligible: AHCI-class lookup */
#include "usbboot.h"        /* ...and whether a USB boot volume survives detach */
#include "string.h"
#include "uno_debug.h"      /* uno_dbg_heartbeat: no-op macro in prod builds */
#ifdef UNO_UUI              /* the legacy core links no scheduler */
#include "../unosched/uno_task.h"   /* the read loop is a place a task may yield */
#endif
#include <stdint.h>
#include <stdlib.h>          /* malloc: handle and node records */

#define MAXVOL   8
#define SECT     512
/* sectors per write when mkfs zeroes the FAT region (16 KB of .bss) - see the
 * batching note in uno_fat_mkfs; 1 sector per call cannot format a large disk
 * inside the freeze watchdog's window */
#define MKFS_ZSECS 32
#define CH_N     8                          /* sector cache lines            */
#define MAXCLUS_WALK 0x100000               /* chain loop guard              */

typedef struct {
    uno_bdev *dev;
    uint64_t  part_lba;                     /* partition start sector        */
    int       fat32;
    uint64_t  fat_start;                    /* abs LBA of FAT #0 (64-bit: a
                                               partition can start past 2^32) */
    uint32_t  fat_sectors;
    uint32_t  nfats;                        /* number of FAT copies to mirror */
    uint64_t  data_start;                   /* abs LBA of cluster 2          */
    uint64_t  root_start;                   /* FAT16: abs LBA of root dir    */
    uint32_t  root_sectors;                 /* FAT16 fixed root              */
    uint32_t  root_clus;                    /* FAT32 root cluster            */
    uint32_t  sec_per_clus;
    uint32_t  clusters;                     /* count of data clusters        */
    uint32_t  next_free;                    /* fat_alloc scan hint (>=2): the
                                               next cluster to try, so a multi-
                                               hundred-cluster write allocates in
                                               amortised O(1) instead of
                                               rescanning the FAT from 2 each
                                               time (the 1.5 MB `put` hang)      */
    uint32_t  serial;
    char      label[12];
    int       used;
    uint64_t  fsinfo_lba;                   /* FAT32 FSInfo sector, 0 = none   */
    int       fsi_dirty;                    /* allocation changed since written */
} fatvol;

static fatvol g_vol[MAXVOL];
static unsigned long g_mount_gen = 1;       /* bumped by uno_fat_remount: kills
                                               every open handle (fat.h)       */
static long long g_free_clus[MAXVOL] = { -1, -1, -1, -1, -1, -1, -1, -1 };
                                            /* free clusters per volume, -1 =
                                               not counted (uno_fat_free_bytes) */
static int    g_nvol;
static int    g_done;

/* ---- tiny sector cache ---------------------------------------------------- *
 * buf is 128-byte aligned: EFI Block IO honours Media->IoAlign and native AHCI
 * DMAs straight out of this buffer, so an unaligned sector buffer silently
 * returns garbage (0xFF fill) on some controllers.  Aligning the member forces
 * the struct stride to preserve the alignment across the whole array. */
typedef struct {
    uno_bdev *dev; uint64_t lba; int valid, dirty, age;
    uint8_t buf[SECT] __attribute__((aligned(128)));
} cline;
static cline g_ch[CH_N];
static int   g_clock;

static void cache_flush_line(cline *c)
{
    if (c->valid && c->dirty && c->dev) { c->dev->write(c->dev, c->lba, 1, c->buf); c->dirty = 0; }
}
static cline *cache_get(uno_bdev *dev, uint64_t lba)
{
    int i, victim = 0, oldest = 0x7fffffff;
    for (i = 0; i < CH_N; i++)
        if (g_ch[i].valid && g_ch[i].dev == dev && g_ch[i].lba == lba) { g_ch[i].age = ++g_clock; return &g_ch[i]; }
    for (i = 0; i < CH_N; i++) {
        if (!g_ch[i].valid) { victim = i; break; }
        if (g_ch[i].age < oldest) { oldest = g_ch[i].age; victim = i; }
    }
    cache_flush_line(&g_ch[victim]);
    g_ch[victim].dev = dev; g_ch[victim].lba = lba; g_ch[victim].valid = 1;
    g_ch[victim].dirty = 0; g_ch[victim].age = ++g_clock;
    if (!dev->read(dev, lba, 1, g_ch[victim].buf)) { g_ch[victim].valid = 0; return 0; }
    return &g_ch[victim];
}
static void cache_put(cline *c) { c->dirty = 1; }

/* ---- bulk sequential reads -------------------------------------------------
 * The sector cache moves ONE sector per device call, which is right for
 * directory walks and FAT chain hops (scattered single sectors, high reuse)
 * and catastrophic for file data. Measured on the ZimaBlade over usbmsc:
 * 1.75 ms per sector plus 38 ms fixed, dead linear, so a 318 KB module cost
 * 1.1 s - 286 KB/s on a bus good for tens of MB/s. Every 512 bytes was a whole
 * Bulk-Only transaction (CBW out, data in, CSW in).
 *
 * uno_bdev.read has always taken a sector COUNT and usbmsc has always chunked
 * at 64 sectors; nothing ever asked it for more than one. This is that ask.
 *
 * STAGED through an aligned buffer rather than read straight into the caller's,
 * deliberately. The cache line above is 128-byte aligned because EFI Block IO
 * honours Media->IoAlign and native AHCI DMAs out of the buffer it is given, so
 * an unaligned destination silently returns 0xFF garbage on some controllers -
 * and a caller's `buf + total` lands wherever it lands. One memcpy over data we
 * just spent milliseconds fetching is not measurable; a silent bad read is. */
#define FAT_BULK_SEC 64                     /* 32 KB, matching usbmsc's chunk */
static uint8_t g_bulk[FAT_BULK_SEC * SECT] __attribute__((aligned(128)));

/* Write back any DIRTY line inside [lba, lba+n) before we read those sectors
 * straight off the device - otherwise the bulk path reads stale contents
 * behind the cache's back. Clean lines need nothing: they already match disk. */
static void cache_flush_range(uno_bdev *dev, uint64_t lba, uint32_t n)
{
    int i;
    for (i = 0; i < CH_N; i++)
        if (g_ch[i].valid && g_ch[i].dirty && g_ch[i].dev == dev &&
            g_ch[i].lba >= lba && g_ch[i].lba < lba + n)
            cache_flush_line(&g_ch[i]);
}
/* Drop (WITHOUT flushing) any cache line inside [lba, lba+n) - for the bulk
 * WRITE path, which pushes whole cluster runs straight to the device. Flushing
 * would be wrong: our just-written data is authoritative, so a stale cached
 * copy of those sectors must be discarded, not written back over it. */
static void cache_invalidate_range(uno_bdev *dev, uint64_t lba, uint32_t n)
{
    int i;
    for (i = 0; i < CH_N; i++)
        if (g_ch[i].valid && g_ch[i].dev == dev &&
            g_ch[i].lba >= lba && g_ch[i].lba < lba + n)
            { g_ch[i].valid = 0; g_ch[i].dirty = 0; }
}
/* FSInfo (FAT32): the free-cluster count and next-free hint other systems
 * read instead of scanning the FAT. Kept current once this driver has counted
 * (uno_fat_free_bytes); until then it is marked unknown (0xFFFFFFFF) the first
 * time an allocation changes, which every checker accepts. Written on the way
 * into every cache flush, so it lands with the FAT changes it describes. */
static uint32_t rd32(const uint8_t *p);
static void     wr32(uint8_t *p, uint32_t v);
static void fsinfo_flush(void)
{
    int i;
    for (i = 0; i < g_nvol; i++) {
        fatvol *v = &g_vol[i];
        cline *c;
        if (!v->fsi_dirty || !v->fsinfo_lba) continue;
        v->fsi_dirty = 0;
        c = cache_get(v->dev, v->fsinfo_lba);
        if (!c) continue;
        if (rd32(c->buf) != 0x41615252u || rd32(c->buf + 484) != 0x61417272u) continue;
        wr32(c->buf + 488, g_free_clus[i] >= 0 ? (uint32_t)g_free_clus[i] : 0xFFFFFFFFu);
        wr32(c->buf + 492, v->next_free >= 2 ? v->next_free : 0xFFFFFFFFu);
        cache_put(c);
    }
}
static void cache_sync(void) { int i; fsinfo_flush(); for (i = 0; i < CH_N; i++) cache_flush_line(&g_ch[i]); }
static void cache_drop(uno_bdev *dev)   /* invalidate a device's lines after raw IO */
{ int i; for (i = 0; i < CH_N; i++) if (g_ch[i].dev == dev) { cache_flush_line(&g_ch[i]); g_ch[i].valid = 0; } }

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24); }
static void     wr16(uint8_t *p, uint16_t v) { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); }
static void     wr32(uint8_t *p, uint32_t v) { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24); }

/* ---- mount one FAT partition at abs LBA `start` --------------------------- */
static int mount_at(uno_bdev *dev, uint64_t start)
{
    uint8_t bs[SECT];
    fatvol v;
    uint32_t tot, rootdir_sectors, fatsz, data_sectors, bytes_per_sec, resv, nfats;
    if (g_nvol >= MAXVOL) return 0;
    if (!dev->read(dev, start, 1, bs)) return 0;
    bytes_per_sec = rd16(bs + 11);
    if (bytes_per_sec != SECT) return 0;                 /* 512 B/s only       */
    if (bs[510] != 0x55 || bs[511] != 0xAA) return 0;
    memset(&v, 0, sizeof v);
    v.dev = dev; v.part_lba = start;
    v.sec_per_clus = bs[13];
    if (!v.sec_per_clus) return 0;
    resv  = rd16(bs + 14);
    nfats = bs[16];
    if (!nfats) return 0;
    tot   = rd16(bs + 19); if (!tot) tot = rd32(bs + 32);
    fatsz = rd16(bs + 22);
    v.fat32 = (fatsz == 0);
    if (v.fat32) fatsz = rd32(bs + 36);
    v.fat_sectors  = fatsz;
    v.nfats        = nfats;
    v.fat_start    = start + resv;                             /* 64-bit LBA   */
    rootdir_sectors = v.fat32 ? 0 : ((rd16(bs + 17) * 32u) + SECT - 1) / SECT;
    v.root_sectors = rootdir_sectors;
    v.data_start   = start + resv + (uint64_t)nfats * fatsz + rootdir_sectors;
    v.root_start   = start + resv + (uint64_t)nfats * fatsz;   /* FAT16 root   */
    /* Crafted-BPB guard: if TotalSectors is below the reserved+FAT+root region,
     * this unsigned subtraction underflows to ~4 billion clusters and the first
     * fat_alloc scan effectively hangs the machine. Compute the metadata span in
     * 64-bit (a huge fatsz can also overflow 32-bit) and reject anything below it. */
    {
        unsigned long long meta = (unsigned long long)resv +
              (unsigned long long)nfats * fatsz + rootdir_sectors;
        if (tot <= meta) return 0;
        data_sectors = (uint32_t)(tot - meta);
    }
    v.clusters     = data_sectors / v.sec_per_clus;
    v.next_free    = 2;                              /* fat_alloc scan hint */
    if (v.clusters > 0x0FFFFFF6u) return 0;         /* implausible: beyond FAT32 max */
    /* classify by cluster count if the BPB was ambiguous */
    if (!v.fat32 && v.clusters < 4085) return 0;    /* FAT12: unsupported - a
                                                       FAT16 mis-mount would
                                                       serve garbage chains */
    if (v.fat32) {
        uint32_t fsi = rd16(bs + 48);
        v.fsinfo_lba = (fsi && fsi != 0xFFFF && fsi < resv) ? start + fsi : 0;
        v.root_clus = rd32(bs + 44);
        v.serial    = rd32(bs + 67);
        memcpy(v.label, bs + 71, 11); v.label[11] = 0;
    } else {
        v.root_clus = 0;
        v.serial    = rd32(bs + 39);
        memcpy(v.label, bs + 43, 11); v.label[11] = 0;
    }
    /* sanity: FAT must sit inside the device */
    if (v.data_start >= dev->sectors) return 0;
    v.used = 1;
    g_vol[g_nvol++] = v;
    return 1;
}

/* ---- partition discovery per disk ----------------------------------------- */
static void scan_disk(uno_bdev *dev)
{
    uint8_t sec[SECT];
    int i;
    if (!dev->read(dev, 0, 1, sec)) return;

    /* GPT? protective/hybrid MBR type 0xEE at entry 0, "EFI PART" at LBA 1 */
    if (sec[450] == 0xEE) {
        uint8_t gh[SECT];
        if (dev->read(dev, 1, 1, gh) && memcmp(gh, "EFI PART", 8) == 0) {
            uint64_t elba = ((uint64_t)rd32(gh + 76) << 32) | rd32(gh + 72);
            uint32_t num  = rd32(gh + 80), esz = rd32(gh + 84), e;
            uint8_t  tbl[SECT];
            /* num/esz come straight off the medium: a crafted/corrupt GPT with
             * num=0xFFFFFFFF would drive billions of sector reads and hang the
             * boot. Clamp the entry count and validate the entry size to the
             * spec range (mirrors installer.c read_src_gpt). */
            if (num > 512) num = 512;
            if (esz < 128 || esz > 4096 || (esz & 7)) return;
            for (e = 0; e < num && g_nvol < MAXVOL; e++) {
                uint64_t entry_byte = (uint64_t)e * esz;
                uint64_t sec_lba = elba + entry_byte / SECT;
                uint32_t off = (uint32_t)(entry_byte % SECT);
                uint64_t first;
                static const uint8_t zero[16] = { 0 };
                if (dev->read(dev, sec_lba, 1, tbl) == 0) break;
                if (memcmp(tbl + off, zero, 16) == 0) continue;   /* unused    */
                first = ((uint64_t)rd32(tbl + off + 36) << 32) | rd32(tbl + off + 32);
                mount_at(dev, first);                 /* try any GUID as FAT   */
            }
            return;
        }
    }

    /* MBR: four primaries; try each FAT type code (and any, mount_at validates) */
    {
        int any = 0;
        for (i = 0; i < 4; i++) {
            const uint8_t *p = sec + 446 + i * 16;
            uint8_t type = p[4];
            uint32_t lba = rd32(p + 8);
            if (!type || !lba) continue;
            if (type == 0x0B || type == 0x0C || type == 0x0E ||   /* FAT32/16  */
                type == 0x06 || type == 0x04 || type == 0x01 ||
                type == 0xEF /* ESP-on-MBR */)
                any |= mount_at(dev, lba);
        }
        if (any) return;
    }

    /* superfloppy: BPB right at LBA 0 (no partition table) */
    mount_at(dev, 0);
}

void uno_fat_init(void)
{
    int i, n;
    if (g_done) return;
    g_done = 1;
    uno_blk_init();
    n = uno_blk_count();
    for (i = 0; i < n; i++) {
        uno_bdev *d = uno_blk_get(i);
        if (d) scan_disk(d);
    }
}

/* flush every dirty cache line to disk (call BEFORE the sector transport
 * changes - e.g. right before ExitBootServices kills firmware Block IO) */
void uno_fat_sync(void) { cache_sync(); }

/* Rebuild the volume table over the CURRENT block-device set, dropping every
 * cached line WITHOUT flushing (the old devices' transport is already gone -
 * the caller synced while it was still alive).  The M3 detach path: firmware
 * Block IO devices out, native AHCI in, same disks re-scanned natively. */
void uno_fat_remount(void)
{
    uno_fat_seq_flush();   /* chains may move under the read cursor */
    int i;
    for (i = 0; i < CH_N; i++) { g_ch[i].valid = 0; g_ch[i].dirty = 0; g_ch[i].dev = 0; }
    g_mount_gen++;          /* every open handle is now dead (fat.h)          */
    for (i = 0; i < MAXVOL; i++) g_free_clus[i] = -1;
    g_nvol = 0;
    g_done = 0;
    uno_fat_init();
}

/* does volume `i` carry a UnoDOS BOOTX64.EFI? */
static int vol_carries_system(int i)
{
    static const char *marks[] = { "EFI\\UNODOS\\BOOTX64.EFI",
                                   "EFI\\BOOT\\BOOTX64.EFI" };
    unsigned char sig[2];
    int m;
    for (m = 0; m < 2; m++)
        if (uno_fat_read(i, marks[m], sig, 2) == 2 && sig[0] == 'M' && sig[1] == 'Z')
            return 1;
    return 0;
}

/* The detach gate: 1 only if a volume a native driver will still reach
 * after the firmware dies actually CARRIES OUR SYSTEM (a UnoDOS
 * BOOTX64.EFI).  A merely-present foreign FAT partition must not count - a
 * USB-booted system would detach away its own boot volume and the
 * firmware-dependent Install app. */
int uno_fat_native_eligible(void)
{
    static const unsigned char cls[3][2] = { { 0x01, 0x06 },   /* AHCI  */
                                             { 0x01, 0x08 },   /* NVMe  */
                                             { 0x08, 0x05 } }; /* SDHCI */
    pci_dev ctl;
    int c, i;
    for (c = 0; c < 3; c++) {
        if (!pci_find_class(cls[c][0], cls[c][1], &ctl)) continue;
        for (i = 0; i < g_nvol; i++) {
            if (!g_vol[i].dev || g_vol[i].dev->pci_dev != ctl.dev ||
                g_vol[i].dev->pci_fn != ctl.fn)
                continue;
            if (vol_carries_system(i)) return 1;
        }
    }
    /* USB (P4/F8).  Matching a PCI class here would be wrong: pci_find_class
     * returns the FIRST serial-bus/USB function, which on a box with an EHCI
     * companion is not the xHCI the stick is on.  usbboot's preflight has
     * already established that the BOOT device is a BOT interface behind an
     * xHCI function - exactly what usbmsc.c reclaims post-detach - so the
     * eligible volume is simply the one on the disk we booted from. */
    if (uno_usbboot_native_ok())
        for (i = 0; i < g_nvol; i++)
            if (g_vol[i].dev && g_vol[i].dev->is_boot && vol_carries_system(i))
                return 1;
    return 0;
}

/* ---- the same question, answered out loud ---------------------------------
 * uno_fat_native_eligible() returns a bit, and a bit is not a diagnosis. When
 * it says no, try_detach() refuses with "no native-reachable volume carries
 * the system" and there the trail ends: you cannot tell whether the controller
 * the system sits on has no native driver at all, or has one that could not
 * find it on PCI, or is simply not where the system lives. On the Surface
 * Laptop Go - whose whole detach plan is "install to the internal eMMC so the
 * SDHCI driver owns the boot volume" - those are three different jobs, and
 * telling them apart currently costs a detach, which is the one step with no
 * way back.
 *
 * So say it while still attached, and say it in a line somebody can read off a
 * screen. Everything here is PCI CONFIG SPACE ONLY: which functions exist and
 * what class they claim. Nothing is mapped and no controller register is
 * touched, because the firmware still owns these devices and reprogramming one
 * underneath it has already corrupted an installer clone mid-write once
 * (blkdev.c). Reading the config header is what the firmware itself expects
 * every OS to do.
 *
 * Bounded, no allocation, safe to call every frame. */
static char *nat_str(char *p, const char *end, const char *s)
{ while (p < end && *s) *p++ = *s++; return p; }
static char *nat_hex2(char *p, const char *end, unsigned v)
{ static const char h[] = "0123456789abcdef";
  if (p < end) *p++ = h[(v >> 4) & 0xF];
  if (p < end) *p++ = h[v & 0xF];
  return p; }
/* the FUNCTION is 3 bits, so one digit - "1f.2" is how everyone writes a PCI
 * address and "1f.02" reads like a second byte of something */
static char *nat_hex1(char *p, const char *end, unsigned v)
{ static const char h[] = "0123456789abcdef";
  if (p < end) *p++ = h[v & 0xF];
  return p; }

int uno_fat_native_status(char *buf, int cap)
{
    static const unsigned char cls[3][2] = { { 0x01, 0x06 },   /* AHCI  */
                                             { 0x01, 0x08 },   /* NVMe  */
                                             { 0x08, 0x05 } }; /* SDHCI */
    static const char *nm[3] = { "ahci", "nvme", "sdhci" };
    char *p = buf, *end;
    pci_dev ctl;
    int c, i, sysvol = -1, found = 0;

    if (!buf || cap < 2) return 0;
    end = buf + cap - 1;

    /* WHERE THE SYSTEM IS. Not "a volume" - the one carrying a UnoDOS
     * BOOTX64.EFI, which is the only volume the gate cares about. */
    for (i = 0; i < g_nvol; i++)
        if (vol_carries_system(i)) { sysvol = i; break; }
    if (sysvol < 0) { p = nat_str(p, end, "sys vol: none found"); *p = 0;
                      return (int)(p - buf); }

    p = nat_str(p, end, "sys on ");
    p = nat_str(p, end, g_vol[sysvol].dev ? g_vol[sysvol].dev->name : "?");
    if (g_vol[sysvol].dev && g_vol[sysvol].dev->pci_dev >= 0) {
        p = nat_str(p, end, " @");
        p = nat_hex2(p, end, (unsigned)g_vol[sysvol].dev->pci_dev);
        if (p < end) *p++ = '.';
        p = nat_hex1(p, end, (unsigned)g_vol[sysvol].dev->pci_fn);
    }

    /* WHAT COULD RECLAIM IT. Every storage class we have a driver for, whether
     * or not it is the one the system is on - a controller that exists but
     * does not match is a completely different problem from one that is not
     * there, and the reader needs to see both. */
    p = nat_str(p, end, "  native:");
    for (c = 0; c < 3; c++) {
        if (!pci_find_class(cls[c][0], cls[c][1], &ctl)) continue;
        found++;
        if (p < end) *p++ = ' ';
        p = nat_str(p, end, nm[c]);
        if (p < end) *p++ = '@';
        p = nat_hex2(p, end, (unsigned)ctl.dev);
        if (p < end) *p++ = '.';
        p = nat_hex1(p, end, (unsigned)ctl.fn);
        if (g_vol[sysvol].dev && g_vol[sysvol].dev->pci_dev == ctl.dev &&
            g_vol[sysvol].dev->pci_fn == ctl.fn)
            p = nat_str(p, end, "*");          /* this is the one, star it */
    }
    if (!found) p = nat_str(p, end, " none on PCI");

    /* USB is not a PCI class match (see the note in native_eligible above), so
     * it gets its own word or the line reads as a flat "no" on the very boot
     * shape the fleet actually uses. */
    if (g_vol[sysvol].dev && g_vol[sysvol].dev->is_boot && uno_usbboot_native_ok())
        p = nat_str(p, end, "  usbmsc*");

    p = nat_str(p, end, uno_fat_native_eligible() ? "  -> reclaimable"
                                                  : "  -> STRANDED");
    *p = 0;
    return (int)(p - buf);
}

int uno_fat_volumes(void) { return g_nvol; }
const char *uno_fat_label(int vol)  { return (vol >= 0 && vol < g_nvol) ? g_vol[vol].label : ""; }
unsigned int uno_fat_serial(int vol){ return (vol >= 0 && vol < g_nvol) ? g_vol[vol].serial : 0; }
/* the block device backing a mounted FAT volume (identity across a remount);
 * used to match a freshly-formatted target volume to the disk it was made on. */
struct uno_bdev *uno_fat_dev(int vol) { return (vol >= 0 && vol < g_nvol) ? g_vol[vol].dev : 0; }

/* ---- FAT table access ----------------------------------------------------- */
static uint32_t fat_get(fatvol *v, uint32_t clus)
{
    if (v->fat32) {
        uint32_t off = clus * 4; uint64_t lba = v->fat_start + off / SECT;
        cline *c = cache_get(v->dev, lba);
        if (!c) return 0x0FFFFFFF;
        return rd32(c->buf + (off % SECT)) & 0x0FFFFFFF;
    } else {
        uint32_t off = clus * 2; uint64_t lba = v->fat_start + off / SECT;
        cline *c = cache_get(v->dev, lba);
        if (!c) return 0xFFFF;
        return rd16(c->buf + (off % SECT));
    }
}
/* Update the entry in EVERY FAT copy. mkfs writes `nfats` mirrored FATs; a
 * driver that only touched FAT#0 leaves the mirror stale, so a chkdsk (or any
 * OS that trusts FAT#1) sees a different allocation state - silent corruption.
 * Each copy k lives at fat_start + k*fat_sectors. */
static void fat_set(fatvol *v, uint32_t clus, uint32_t val)
{
    uint32_t k, nf = v->nfats ? v->nfats : 1;
    if (v->fat32) {
        uint32_t off = clus * 4;
        for (k = 0; k < nf; k++) {
            uint64_t lba = v->fat_start + (uint64_t)k * v->fat_sectors + off / SECT;
            cline *c = cache_get(v->dev, lba);
            if (!c) return;
            wr32(c->buf + (off % SECT), (rd32(c->buf + (off % SECT)) & 0xF0000000) | (val & 0x0FFFFFFF));
            cache_put(c);
        }
    } else {
        uint32_t off = clus * 2;
        for (k = 0; k < nf; k++) {
            uint64_t lba = v->fat_start + (uint64_t)k * v->fat_sectors + off / SECT;
            cline *c = cache_get(v->dev, lba);
            if (!c) return;
            wr16(c->buf + (off % SECT), (uint16_t)val);
            cache_put(c);
        }
    }
}
static int fat_eoc(fatvol *v, uint32_t c)
{ return v->fat32 ? (c >= 0x0FFFFFF8) : (c >= 0xFFF8); }

static uint64_t clus_lba(fatvol *v, uint32_t clus)
{ return v->data_start + (uint64_t)(clus - 2) * v->sec_per_clus; }

/* ---- free-space accounting -------------------------------------------------
 * Counted once by scanning the FAT (uno_fat_free_bytes, on first ask), then
 * kept current by every allocation and free. -1 = not counted yet. */
static void free_note(fatvol *v, long long d)
{
    int i = (int)(v - g_vol);
    if (i >= 0 && i < MAXVOL && g_free_clus[i] >= 0) g_free_clus[i] += d;
    v->fsi_dirty = 1;
}

/* allocate one free cluster, mark EOC; 0 = disk full */
static uint32_t fat_alloc(fatvol *v)
{
    uint32_t c, end = v->clusters + 2;
    uint32_t start = (v->next_free >= 2 && v->next_free < end) ? v->next_free : 2;
    /* scan from the hint to the end, then wrap 2..start. This keeps allocation
     * of a long chain amortised O(1) per cluster instead of O(clusters) - the
     * old "from 2 every time" scan made a multi-hundred-cluster write O(n^2)
     * AND thrashed the sector cache (each rescan re-read FAT sectors that the
     * data writes had just evicted), which hung the 1.5 MB `put` on firmware
     * BlockIO. */
    for (c = start; c < end; c++)
        if (fat_get(v, c) == 0) {
            fat_set(v, c, v->fat32 ? 0x0FFFFFFF : 0xFFFF);
            v->next_free = c + 1;
            free_note(v, -1);
            return c;
        }
    for (c = 2; c < start; c++)
        if (fat_get(v, c) == 0) {
            fat_set(v, c, v->fat32 ? 0x0FFFFFFF : 0xFFFF);
            v->next_free = c + 1;
            free_note(v, -1);
            return c;
        }
    return 0;
}
static void fat_free_chain(fatvol *v, uint32_t clus)
{
    uint32_t guard = 0;
    while (clus >= 2 && !fat_eoc(v, clus) && guard++ < MAXCLUS_WALK) {
        uint32_t next = fat_get(v, clus);
        fat_set(v, clus, 0);
        free_note(v, 1);
        clus = next;
    }
}

/* ---- directory model ------------------------------------------------------ *
 * A directory is a sequence of 32-byte entries.  We iterate the sequence of
 * sectors that back it (FAT16 fixed root = a flat run; else a cluster chain)
 * via a small cursor so read/list/write share one walker. */
typedef struct {
    fatvol  *v;
    int      is_fixed;                      /* FAT16 root                    */
    int      bad;                           /* start cluster < 2 (invalid)   */
    uint64_t lba;                           /* current sector (64-bit LBA)   */
    uint32_t clus;                          /* current cluster (chained)     */
    uint32_t sec_in_clus;
    uint32_t fixed_left;                    /* sectors left (fixed root)     */
    uint32_t guard;
} dircur;

static void dir_open(dircur *d, fatvol *v, uint32_t start_clus, int fixed_root)
{
    d->v = v; d->guard = 0; d->bad = 0;
    if (fixed_root) {
        d->is_fixed = 1; d->lba = v->root_start; d->fixed_left = v->root_sectors;
    } else if (start_clus < 2) {
        /* a cluster < 2 is the FAT/root region, not data: a directory whose
         * chain head is 0/1 (corrupt, or a ".."/"." storing cluster 0) must
         * not be walked, or clus_lba() lands the cursor in metadata and a
         * write plants dir entries into the FAT. Present it as an empty dir. */
        d->is_fixed = 0; d->bad = 1; d->clus = start_clus;
        d->sec_in_clus = 0; d->lba = 0;
    } else {
        d->is_fixed = 0; d->clus = start_clus; d->sec_in_clus = 0;
        d->lba = clus_lba(v, start_clus);
    }
}
/* advance to the next sector; 0 = end of directory */
static int dir_next(dircur *d)
{
    if (++d->guard > MAXCLUS_WALK) return 0;
    if (d->is_fixed) {
        if (d->fixed_left <= 1) return 0;
        d->fixed_left--; d->lba++;
        return 1;
    }
    if (++d->sec_in_clus < d->v->sec_per_clus) { d->lba++; return 1; }
    {
        uint32_t next = fat_get(d->v, d->clus);
        if (fat_eoc(d->v, next) || next < 2) return 0;
        d->clus = next; d->sec_in_clus = 0; d->lba = clus_lba(d->v, next);
        return 1;
    }
}

/* pack "name.ext" -> 11-byte padded 8.3 (uppercased). returns 0 on bad name */
static int pack83(const char *n, uint8_t out[11])
{
    int i = 0, j = 0;
    memset(out, ' ', 11);
    for (; n[i] && n[i] != '.' && j < 8; i++) {
        char c = n[i]; if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        out[j++] = (uint8_t)c;
    }
    while (n[i] && n[i] != '.') i++;
    if (n[i] == '.') {
        i++; j = 8;
        for (; n[i] && j < 11; i++) {
            char c = n[i]; if (c >= 'a' && c <= 'z') c = (char)(c - 32);
            out[j++] = (uint8_t)c;
        }
    }
    return out[0] != ' ';
}
static void unpack83(const uint8_t *e, char *out)
{
    int i, k = 0;
    for (i = 0; i < 8 && e[i] != ' '; i++) out[k++] = (char)e[i];
    if (e[8] != ' ') { out[k++] = '.'; for (i = 8; i < 11 && e[i] != ' '; i++) out[k++] = (char)e[i]; }
    out[k] = 0;
}

/* find entry `name83` in the directory rooted at start_clus/fixed_root.
 * fills *lba,*off of the 32-byte entry and returns 1; else 0. */
static int dir_find(fatvol *v, uint32_t start_clus, int fixed,
                    const uint8_t name83[11], uint64_t *lba, int *off)
{
    dircur d; dir_open(&d, v, start_clus, fixed);
    if (d.bad) return 0;
    do {
        cline *c = cache_get(v->dev, d.lba);
        int i;
        if (!c) return 0;
        for (i = 0; i < SECT; i += 32) {
            uint8_t *e = c->buf + i;
            if (e[0] == 0x00) return 0;               /* end of dir           */
            if (e[0] == 0xE5) continue;               /* deleted              */
            if ((e[11] & 0x0F) == 0x0F) continue;     /* LFN                  */
            if (e[11] & 0x08) continue;               /* volume label         */
            if (memcmp(e, name83, 11) == 0) { *lba = d.lba; *off = i; return 1; }
        }
    } while (dir_next(&d));
    return 0;
}

/* walk a backslash path to its parent dir + leaf 8.3; returns 1 on success.
 * start_clus/fixed describe the parent directory to search/insert in. */
static int resolve_parent(fatvol *v, const char *path,
                          uint32_t *start_clus, int *fixed, uint8_t leaf[11])
{
    const char *seg = path;
    uint32_t clus = v->fat32 ? v->root_clus : 0;
    int fx = v->fat32 ? 0 : 1;
    while (*seg == '\\' || *seg == '/') seg++;
    for (;;) {
        const char *slash = seg; char part[16]; int pl = 0;
        while (*slash && *slash != '\\' && *slash != '/') slash++;
        while (seg < slash && pl < 15) part[pl++] = *seg++;
        part[pl] = 0;
        /* "." / ".." are not addressable components here: honouring them would
         * chase a stored parent/self link (whose cluster may be 0) out of the
         * data region. Reject them outright. */
        if (part[0] == '.' && (part[1] == 0 || (part[1] == '.' && part[2] == 0)))
            return 0;
        if (!*slash) {                                /* leaf                 */
            *start_clus = clus; *fixed = fx;
            return pack83(part, leaf);
        }
        {                                             /* descend into a subdir */
            uint8_t d83[11]; uint64_t elba; int eoff; cline *c;
            if (!pack83(part, d83)) return 0;
            if (!dir_find(v, clus, fx, d83, &elba, &eoff)) return 0;
            c = cache_get(v->dev, elba);
            if (!c || !(c->buf[eoff + 11] & 0x10)) return 0;    /* not a dir   */
            clus = ((uint32_t)rd16(c->buf + eoff + 20) << 16) | rd16(c->buf + eoff + 26);
            if (clus < 2) return 0;                   /* subdir head must be data */
            fx = 0;
        }
        seg = slash + 1;
    }
}

/* resolve `dir` ("" or NULL = root; else a backslash path) to the directory's
 * start for a cursor: fills *clus,*fixed and returns 1, else 0. */
static int dir_locate(fatvol *v, const char *dir, uint32_t *clus, int *fixed)
{
    uint8_t leaf[11]; uint64_t elba; int eoff; cline *c;
    if (!dir || !dir[0]) {
        *clus = v->fat32 ? v->root_clus : 0; *fixed = v->fat32 ? 0 : 1;
        return 1;
    }
    /* resolve_parent leaves us at the dir's own parent + leaf name; open it */
    if (!resolve_parent(v, dir, clus, fixed, leaf)) return 0;
    if (!dir_find(v, *clus, *fixed, leaf, &elba, &eoff)) return 0;
    c = cache_get(v->dev, elba);
    if (!c || !(c->buf[eoff + 11] & 0x10)) return 0;    /* not a dir          */
    *clus = ((uint32_t)rd16(c->buf + eoff + 20) << 16) | rd16(c->buf + eoff + 26);
    if (*clus < 2) return 0;                            /* subdir head must be data */
    *fixed = 0;
    return 1;
}

/* ---- public: is this path a directory? ------------------------------------
 * dir_locate is already exactly this question - it succeeds for the root and
 * for a real subdirectory and fails for a plain file, a missing name, or a
 * "."/".." component.  Callers used to ask it of uno_fat_list_ex instead,
 * which answers "how many entries did I see" (0 for a file AND 0 for an empty
 * directory), so every FAT path read as a directory.  This says what it means. */
int uno_fat_isdir(int vol, const char *path)
{
    uint32_t clus; int fixed;
    if (vol < 0 || vol >= g_nvol) return 0;
    return dir_locate(&g_vol[vol], path, &clus, &fixed) ? 1 : 0;
}

/* ---- public: list --------------------------------------------------------- */
int uno_fat_list(int vol, const char *dir, char (*names)[13], int maxn)
{
    fatvol *v; uint32_t clus; int fixed, cnt = 0;
    if (vol < 0 || vol >= g_nvol) return 0;
    v = &g_vol[vol];
    if (!dir_locate(v, dir, &clus, &fixed)) return 0;
    {
        dircur d; dir_open(&d, v, clus, fixed);
        if (d.bad) return 0;
        do {
            cline *c = cache_get(v->dev, d.lba); int i;
            if (!c) break;
            for (i = 0; i < SECT; i += 32) {
                uint8_t *e = c->buf + i;
                if (e[0] == 0x00) return cnt;
                if (e[0] == 0xE5 || (e[11] & 0x0F) == 0x0F || (e[11] & 0x08)) continue;
                if (e[11] & 0x10) continue;           /* skip subdirs in listing */
                if (cnt < maxn) unpack83(e, names[cnt]);
                cnt++;
            }
        } while (dir_next(&d));
    }
    return cnt;
}

/* like uno_fat_list, but with metadata (dir flag + size) and INCLUDING
 * subdirectory entries; "."/"..", volume labels, LFN and deleted entries are
 * skipped.  Returns the total entry count (may exceed maxn). */
int uno_fat_list_ex(int vol, const char *dir, uno_fat_entry *ents, int maxn)
{
    fatvol *v; uint32_t clus; int fixed, cnt = 0;
    if (vol < 0 || vol >= g_nvol) return 0;
    v = &g_vol[vol];
    if (!dir_locate(v, dir, &clus, &fixed)) return 0;
    {
        dircur d; dir_open(&d, v, clus, fixed);
        if (d.bad) return 0;
        do {
            cline *c = cache_get(v->dev, d.lba); int i;
            if (!c) break;
            for (i = 0; i < SECT; i += 32) {
                uint8_t *e = c->buf + i;
                if (e[0] == 0x00) return cnt;
                if (e[0] == 0xE5 || (e[11] & 0x0F) == 0x0F || (e[11] & 0x08)) continue;
                if (e[0] == '.') continue;            /* "." and ".."          */
                if (cnt < maxn) {
                    unpack83(e, ents[cnt].name);
                    ents[cnt].is_dir = (e[11] & 0x10) ? 1 : 0;
                    ents[cnt].size   = (long)rd32(e + 28);
                }
                cnt++;
            }
        } while (dir_next(&d));
    }
    return cnt;
}

/* ---- public: read --------------------------------------------------------- */
/* locate a file's directory entry and pull out its start cluster + size */
static int file_locate(fatvol *v, const char *path, uint32_t *clus, uint32_t *size)
{
    uint32_t pclus; int fixed; uint8_t leaf[11];
    uint64_t elba; int eoff; cline *c;
    if (!resolve_parent(v, path, &pclus, &fixed, leaf)) return 0;
    if (!dir_find(v, pclus, fixed, leaf, &elba, &eoff)) return 0;
    c = cache_get(v->dev, elba); if (!c) return 0;
    *clus = ((uint32_t)rd16(c->buf + eoff + 20) << 16) | rd16(c->buf + eoff + 26);
    *size = rd32(c->buf + eoff + 28);
    return 1;
}

long uno_fat_size(int vol, const char *path)
{
    uint32_t clus, size;
    if (vol < 0 || vol >= g_nvol) return -1;
    if (!file_locate(&g_vol[vol], path, &clus, &size)) return -1;
    return (long)size;
}

/* Read `max` bytes starting at byte `off`.  Media files run far larger than
 * anything this port wants resident, so the audio decoders stream through
 * here instead of slurping whole files: walk the cluster chain to the one
 * holding `off`, then copy from that point. */
/* Sequential-read cursor.
 *
 * Walking the cluster chain from byte 0 on every call makes streaming a file
 * quadratic: read N of a large file and you have walked N/2 chains. On QEMU's
 * cached vvfat that is invisible; on real storage it is why audio playback
 * skipped. One cursor is enough - the media layer streams one file at a time -
 * and it only ever SKIPS work, so a miss is just the old behaviour. */
static struct {
    int      vol;
    char     path[80];
    long     off;                       /* byte offset this cluster starts at */
    uint32_t clus;
    int      valid;                     /* the (off->clus) cursor is live     */
    /* Resolved directory lookup for the same (vol,path). file_locate walks
     * resolve_parent + dir_find on EVERY uno_fat_read_at; while a decoder
     * streams one file that is the same path over and over, so cache the
     * start-cluster + size and skip the whole directory walk. Invalidated by
     * uno_fat_seq_flush, which every write/delete/rename already calls. */
    int      loc_valid;
    uint32_t start;
    uint32_t size;
} g_seq;

static int seq_hit(int vol, const char *path, long off, uint32_t *clus, long *rem)
{
    int i;
    if (!g_seq.valid || g_seq.vol != vol || off < g_seq.off) return 0;
    for (i = 0; i < 79 && path[i]; i++)
        if (g_seq.path[i] != path[i]) return 0;
    if (g_seq.path[i] != 0 || path[i] != 0) return 0;
    *clus = g_seq.clus;
    *rem  = off - g_seq.off;            /* bytes from this cluster's start    */
    return 1;
}

/* Counts every event that can move a cluster chain or renumber the volumes:
 * a write, a delete, a rename, a mount. A reader that gave the processor away
 * in the middle of a file (uno_fat_read_at, below) compares it on the way back
 * in. It rides on uno_fat_seq_flush because that is already called at exactly
 * those events, for the same reason. */
static unsigned long g_chain_gen;

static void seq_save(int vol, const char *path, long off, uint32_t clus)
{
    int i;
    for (i = 0; i < 79 && path[i]; i++) g_seq.path[i] = path[i];
    g_seq.path[i] = 0;
    g_seq.vol = vol; g_seq.off = off; g_seq.clus = clus; g_seq.valid = 1;
}

/* any write/delete/rename can move a chain out from under the cursor AND change
 * a path's start-cluster/size, so drop both the cursor and the location cache */
void uno_fat_seq_flush(void) { g_seq.valid = 0; g_seq.loc_valid = 0; g_chain_gen++; }

/* file_locate, but served from the g_seq cache when this is the same (vol,path)
 * we last resolved. A fresh resolution resets the sequential cursor, since the
 * (off->clus) cursor belongs to whatever file we were previously streaming. */
static int file_locate_cached(int vol, fatvol *v, const char *path,
                              uint32_t *clus, uint32_t *size)
{
    int i;
    if (g_seq.loc_valid && g_seq.vol == vol) {
        for (i = 0; i < 79 && path[i]; i++)
            if (g_seq.path[i] != path[i]) goto miss;
        if (g_seq.path[i] == 0 && path[i] == 0) {
            *clus = g_seq.start; *size = g_seq.size; return 1;
        }
    }
miss:
    if (!file_locate(v, path, clus, size)) return 0;
    for (i = 0; i < 79 && path[i]; i++) g_seq.path[i] = path[i];
    g_seq.path[i] = 0;
    g_seq.vol = vol; g_seq.start = *clus; g_seq.size = *size;
    g_seq.loc_valid = 1; g_seq.valid = 0;   /* new file: cursor not yet placed */
    return 1;
}

long uno_fat_read_at(int vol, const char *path, long off,
                     unsigned char *buf, long max)
{
    fatvol *v; uint32_t clus, size; long total = 0;
    uint32_t bpc, guard = 0, skip_sec;
    long skip_byte, walked = 0;
    if (vol < 0 || vol >= g_nvol || off < 0) return -1;
    v = &g_vol[vol];
    if (!file_locate_cached(vol, v, path, &clus, &size)) return -1;
    if (off >= (long)size) return 0;
    if (max > (long)size - off) max = (long)size - off;
    if (max <= 0) return 0;

    /* walk whole clusters until `off` falls inside the current one, resuming
       from the sequential cursor when this read continues the last one */
    bpc = v->sec_per_clus * SECT;
    { uint32_t c2; long rem;
      if (seq_hit(vol, path, off, &c2, &rem)) { clus = c2; walked = off - rem; off = rem; }
    }
    while (off >= (long)bpc && clus >= 2 && !fat_eoc(v, clus)
           && guard++ < MAXCLUS_WALK) {
        clus = fat_get(v, clus);
        off -= (long)bpc;
        walked += (long)bpc;
    }
    if (clus >= 2 && !fat_eoc(v, clus)) seq_save(vol, path, walked, clus);
    skip_sec  = (uint32_t)(off / SECT);        /* sectors into this cluster    */
    skip_byte = off % SECT;                    /* bytes into that sector       */

    guard = 0;
    while (total < max && clus >= 2 && !fat_eoc(v, clus) && guard++ < MAXCLUS_WALK) {
        uint32_t s = skip_sec;
#ifdef UNO_UUI
        /* THE ONE PLACE THIS FILE GIVES THE PROCESSOR AWAY. A task reading a
         * large file would otherwise hold the machine for the whole read, which
         * is the frozen desktop tasks exist to remove. On the main flow this is
         * a load and a branch.
         *
         * It is at the TOP of the loop because that is where nothing is half
         * done: no cache line is held, g_bulk has been copied out, and `clus`
         * names the next cluster to read. While this task is away other flows
         * may read any file (they share only g_bulk and the sequential cursor,
         * and neither is live here). What they must not do unnoticed is move
         * THIS file's chain or remount the volume - `clus` and `v` would then
         * describe a file that is no longer there. So that is detected and the
         * read fails; it does not carry on into clusters that now belong to
         * something else. A caller sees -1, the same as a file that vanished. */
        if (uno_task_self()) {
            unsigned long gen = g_chain_gen;
            uno_task_checkpoint();
            if (gen != g_chain_gen) return -1;
        }
#endif
        /* BULK ARM: take the whole remaining run of this cluster in one device
         * transaction. Only when we are sector-aligned (skip_byte == 0) and
         * want at least two sectors - a single sector is what the cache is for,
         * and routing it here would lose the reuse that makes directory walks
         * cheap.
         *
         * Within one cluster only. Coalescing across CONSECUTIVE clusters would
         * go further on a fragmented volume, but it needs the chain walked
         * ahead of the read and this arm alone divides the transaction count by
         * sectors-per-cluster, which on a FAT32 volume is 8 to 64. */
        if (skip_byte == 0) {
            long wantsec = (max - total) / SECT;
            uint32_t nsec;
            /* CONSECUTIVE-CLUSTER RUN, the arm that actually pays. Within one
             * cluster the transaction is capped at sectors-per-cluster, and
             * this volume has 8 (4 KB clusters) - measured 1127 ms -> 371 ms,
             * only 3x, because 8 sectors is still a small transfer. Walking
             * the chain while it stays contiguous gets to the 64-sector
             * transaction usbmsc was always willing to do.
             *
             * WHOLE CLUSTERS ONLY, deliberately: it means the advance is just
             * "the cluster after the run" with no partial-cluster bookkeeping,
             * which is where this kind of loop goes wrong. A tail shorter than
             * a cluster, or a read starting mid-cluster, falls through to the
             * paths below unchanged. */
            uint32_t maxcl = FAT_BULK_SEC / v->sec_per_clus;
            if (s == 0 && maxcl >= 1 && wantsec >= (long)v->sec_per_clus) {
                uint32_t ncl = 1, last = clus, nxt;
                while (ncl < maxcl &&
                       (long)((ncl + 1) * v->sec_per_clus) <= wantsec) {
                    nxt = fat_get(v, last);
                    if (nxt != last + 1 || nxt < 2 || fat_eoc(v, nxt)) break;
                    last = nxt; ncl++;
                }
                nsec = ncl * v->sec_per_clus;
                {
                    uint64_t lba = clus_lba(v, clus);
                    cache_flush_range(v->dev, lba, nsec);
                    if (v->dev->read(v->dev, lba, nsec, g_bulk)) {
                        memcpy(buf + total, g_bulk, (size_t)nsec * SECT);
                        total += (long)nsec * SECT;
                        clus = fat_get(v, last);   /* the cluster AFTER the run */
                        skip_sec = 0;
                        continue;                  /* outer loop, chain advanced */
                    }
                    /* a failed bulk read falls through to the arms below */
                }
            }
            nsec = v->sec_per_clus - s;
            if ((long)nsec > wantsec)   nsec = (uint32_t)wantsec;
            if (nsec > FAT_BULK_SEC)    nsec = FAT_BULK_SEC;
            if (nsec >= 2) {
                uint64_t lba = clus_lba(v, clus) + s;
                cache_flush_range(v->dev, lba, nsec);
                if (v->dev->read(v->dev, lba, nsec, g_bulk)) {
                    memcpy(buf + total, g_bulk, (size_t)nsec * SECT);
                    total += (long)nsec * SECT;
                    s += nsec;
                }
                /* a failed bulk read falls through to the per-sector path,
                 * which reports the error exactly as it always did */
            }
        }
        for (; s < v->sec_per_clus && total < max; s++) {
            cline *cc = cache_get(v->dev, clus_lba(v, clus) + s);
            long n = SECT - skip_byte;
            if (n > max - total) n = max - total;
            if (!cc) return total;
            memcpy(buf + total, cc->buf + skip_byte, (size_t)n);
            total += n;
            skip_byte = 0;
        }
        skip_sec = 0;
        clus = fat_get(v, clus);
    }
    return total;
}

long uno_fat_read(int vol, const char *path, unsigned char *buf, long max)
{
    return uno_fat_read_at(vol, path, 0, buf, max);
}

/* ---- public: write (create/overwrite) ------------------------------------- */
static int dir_alloc_slot(fatvol *v, uint32_t pclus, int fixed, uint64_t *lba, int *off);
struct fnode;
static struct fnode *node_find(int vol, uint64_t elba, int eoff);
static void node_orphan(struct fnode *n);

int uno_fat_write(int vol, const char *path, const unsigned char *buf, long len)
{
    uno_fat_seq_flush();   /* chains may move under the read cursor */
    fatvol *v; uint32_t pclus; int fixed; uint8_t leaf[11];
    uint64_t elba; int eoff; cline *c;
    uint32_t first = 0, prev = 0, need, made = 0;
    uint32_t old_chain = 0;
    int created = 0;
    long left = len;
    if (vol < 0 || vol >= g_nvol) return 0;
    v = &g_vol[vol];
    if (v->dev->write == 0) return 0;
    if (!resolve_parent(v, path, &pclus, &fixed, leaf)) return 0;

    /* if the file exists, reuse the entry; else alloc. S-FAT-28: capture the
     * old chain but DON'T free it yet - freeing before the new chain is built
     * means an ENOSPC mid-write leaves the entry pointing at freed clusters
     * that another file can then claim (cross-link corruption). Free it only
     * after the new chain and entry are committed. */
    if (dir_find(v, pclus, fixed, leaf, &elba, &eoff)) {
        struct fnode *on = node_find(vol, elba, eoff);
        c = cache_get(v->dev, elba); if (!c) return 0;
        old_chain = ((uint32_t)rd16(c->buf + eoff + 20) << 16) | rd16(c->buf + eoff + 26);
        /* open through a handle: that handle keeps reading the old contents,
         * and frees them when it closes ("Files by handle", below) */
        if (on) { node_orphan(on); old_chain = 0; }
    } else {
        if (!dir_alloc_slot(v, pclus, fixed, &elba, &eoff)) return 0;
        c = cache_get(v->dev, elba); if (!c) return 0;
        memset(c->buf + eoff, 0, 32);
        memcpy(c->buf + eoff, leaf, 11);
        c->buf[eoff + 11] = 0x20;                     /* archive              */
        cache_put(c);   /* mark dirty NOW: fat_alloc's free-scan below churns
                           the 8-line cache, and evicting a clean line DISCARDS
                           the name - the final entry-fill then re-reads the
                           old sector and stamps cluster/size into a slot whose
                           name is zeroed (invisible file, leaked chain) */
        created = 1;
    }

    /* Write the data, coalescing physically-CONTIGUOUS freshly-allocated
     * clusters into one straight-through dev->write. This mirrors the bulk READ
     * arm: whole runs of up to FAT_BULK_SEC sectors go to the device in a single
     * transaction out of the aligned staging buffer, and the overlapping cache
     * lines are dropped rather than read-modify-written a sector at a time. The
     * old path did one cache_get (a device READ) + tmp[512] memset/memcpy per
     * sector; on real storage that is the same per-sector transaction count the
     * read path's bulk arm was added to kill. */
    need = (uint32_t)((len + (long)v->sec_per_clus * SECT - 1) / ((long)v->sec_per_clus * SECT));
    {
        uint32_t maxcl = FAT_BULK_SEC / v->sec_per_clus;   /* clusters per xfer */
        uint32_t carry = 0;                 /* a cluster allocated, not yet written */
        if (maxcl < 1) maxcl = 1;
        while (made < need) {
            uint32_t runstart, last, run = 1, nsec;
            uint64_t base;
            long src;
            uint32_t cl, done;
            /* head of the run: reuse a carried-over allocation, else grab one */
            if (carry) { cl = carry; carry = 0; }
            else {
                cl = fat_alloc(v);
                uno_dbg_heartbeat();
                if (!cl) goto wr_fail;
                if (!first) first = cl; else fat_set(v, prev, cl);
                prev = cl;
            }
            runstart = last = cl;
            /* extend the run with clusters that come out physically contiguous */
            while (run < maxcl && made + run < need) {
                uint32_t nc = fat_alloc(v);
                uno_dbg_heartbeat();
                if (!nc) goto wr_fail;
                fat_set(v, prev, nc); prev = nc;
                if (nc == last + 1) { last = nc; run++; }
                else { carry = nc; break; }  /* discontiguous: head of next run */
            }
            /* stage + write the run's sectors. maxcl caps a run at FAT_BULK_SEC
             * sectors, but a single cluster can itself exceed the staging buffer
             * (>32 KB clusters), so transfer in FAT_BULK_SEC batches, zero-
             * padding a short tail. `left` = bytes of the file still unwritten
             * at this run's start; it is read (not mutated) inside the loop. */
            nsec = run * v->sec_per_clus;
            base = clus_lba(v, runstart);
            src  = len - left;
            for (done = 0; done < nsec; ) {
                uint32_t batch = nsec - done;
                long byteoff, avail, take;
                if (batch > FAT_BULK_SEC) batch = FAT_BULK_SEC;
                byteoff = (long)done * SECT;
                avail   = left - byteoff;               /* real bytes still due */
                if (avail < 0) avail = 0;
                take = (long)batch * SECT;
                if (avail > take) avail = take;
                if (avail) memcpy(g_bulk, buf + src + byteoff, (size_t)avail);
                if (avail < take) memset(g_bulk + avail, 0, (size_t)(take - avail));
                if (!v->dev->write(v->dev, base + done, batch, g_bulk)) goto wr_fail;
                cache_invalidate_range(v->dev, base + done, batch);
                done += batch;
            }
            left -= (left < (long)nsec * SECT) ? left : (long)nsec * SECT;
            made += run;
        }
    }

    /* fill the directory entry (re-fetch: fat ops may have evicted the line) */
    c = cache_get(v->dev, elba); if (!c) goto wr_fail;
    wr16(c->buf + eoff + 26, (uint16_t)(first & 0xFFFF));         /* lo cluster */
    wr16(c->buf + eoff + 20, (uint16_t)((first >> 16) & 0xFFFF)); /* hi cluster */
    wr32(c->buf + eoff + 28, (uint32_t)len);                     /* size       */
    cache_put(c);
    /* new chain + entry committed: NOW it is safe to free the old chain (and
     * only if it isn't the same chain we just wrote, which can't happen here
     * since fat_alloc never returns an in-use cluster). */
    if (old_chain >= 2 && old_chain != first) fat_free_chain(v, old_chain);
    cache_sync();
    cache_drop(v->dev);
    return 1;

    /* Any failure after the slot was stamped: unwind so nothing leaks. Free the
     * partial new chain, and if WE created the directory entry, delete it (an
     * overwrite of an existing file leaves that file's entry + old_chain intact
     * - the pre-existing file survives, which is the safe outcome). The old
     * chain is never freed on this path, so it is never orphaned. */
wr_fail:
    if (first) fat_free_chain(v, first);
    if (created) {
        cline *ec = cache_get(v->dev, elba);
        if (ec) { ec->buf[eoff] = 0xE5; cache_put(ec); }
    }
    cache_sync();
    cache_drop(v->dev);
    return 0;
}

/* find (or grow into) a free 32-byte slot in a directory */
static int dir_alloc_slot(fatvol *v, uint32_t pclus, int fixed, uint64_t *lba, int *off)
{
    dircur d; dir_open(&d, v, pclus, fixed);
    if (d.bad) return 0;
    do {
        cline *c = cache_get(v->dev, d.lba); int i;
        if (!c) return 0;
        for (i = 0; i < SECT; i += 32) {
            uint8_t *e = c->buf + i;
            if (e[0] == 0x00 || e[0] == 0xE5) { *lba = d.lba; *off = i; return 1; }
        }
    } while (dir_next(&d));
    /* FAT32 subdir: grow the chain by one cluster of empty entries */
    if (!fixed && v->fat32) {
        uint32_t nc = fat_alloc(v), s;
        if (!nc) return 0;
        fat_set(v, d.clus, nc);
        for (s = 0; s < v->sec_per_clus; s++) {
            cline *cc = cache_get(v->dev, clus_lba(v, nc) + s);
            if (cc) { memset(cc->buf, 0, SECT); cache_put(cc); }
        }
        *lba = clus_lba(v, nc); *off = 0;
        return 1;
    }
    return 0;                                          /* fixed root full      */
}

/* ---- public: delete ------------------------------------------------------- */
int uno_fat_delete(int vol, const char *path)
{
    uno_fat_seq_flush();   /* chains may move under the read cursor */
    fatvol *v; uint32_t pclus; int fixed; uint8_t leaf[11];
    uint64_t elba; int eoff; cline *c; uint32_t clus;
    if (vol < 0 || vol >= g_nvol) return 0;
    v = &g_vol[vol];
    if (v->dev->write == 0) return 0;
    if (!resolve_parent(v, path, &pclus, &fixed, leaf)) return 0;
    if (!dir_find(v, pclus, fixed, leaf, &elba, &eoff)) return 0;
    c = cache_get(v->dev, elba); if (!c) return 0;
    clus = ((uint32_t)rd16(c->buf + eoff + 20) << 16) | rd16(c->buf + eoff + 26);
    c->buf[eoff] = 0xE5; cache_put(c);
    { struct fnode *on = node_find(vol, elba, eoff);
      if (on) { node_orphan(on); clus = 0; } }   /* its handle frees it later */
    if (clus >= 2) fat_free_chain(v, clus);
    cache_sync(); cache_drop(v->dev);
    return 1;
}

/* ---- public: mkdir -------------------------------------------------------- */
int uno_fat_mkdir(int vol, const char *path)
{
    fatvol *v; uint32_t pclus; int fixed; uint8_t leaf[11];
    uint64_t elba; int eoff; cline *c;
    uint32_t nc = 0, dotdot, s;
    if (vol < 0 || vol >= g_nvol) return 0;
    v = &g_vol[vol];
    if (v->dev->write == 0) return 0;
    if (!resolve_parent(v, path, &pclus, &fixed, leaf)) return 0;
    if (dir_find(v, pclus, fixed, leaf, &elba, &eoff)) return 0;  /* exists    */

    if (!dir_alloc_slot(v, pclus, fixed, &elba, &eoff)) return 0;
    c = cache_get(v->dev, elba); if (!c) return 0;
    memset(c->buf + eoff, 0, 32);
    memcpy(c->buf + eoff, leaf, 11);
    c->buf[eoff + 11] = 0x10;                         /* directory            */
    cache_put(c);   /* mark dirty NOW - same eviction trap as uno_fat_write:
                       fat_alloc's free-scan can evict the line, and a clean
                       eviction discards the name */

    nc = fat_alloc(v);
    if (!nc) goto md_undo;                            /* disk full: undo slot */
    /* zero the directory's cluster (a 0x00 first byte = end-of-dir) */
    for (s = 0; s < v->sec_per_clus; s++) {
        cline *cc = cache_get(v->dev, clus_lba(v, nc) + s);
        if (!cc) goto md_undo;
        memset(cc->buf, 0, SECT); cache_put(cc);
    }
    /* "." = this dir; ".." = the parent - except the root, whose ".." link is
       cluster 0 by the FAT spec (even on FAT32, where the real root cluster
       is elsewhere) */
    dotdot = (fixed || (v->fat32 && pclus == v->root_clus)) ? 0 : pclus;
    {
        cline *cc = cache_get(v->dev, clus_lba(v, nc));
        if (!cc) goto md_undo;
        memcpy(cc->buf, ".          ", 11);
        cc->buf[11] = 0x10;
        wr16(cc->buf + 26, (uint16_t)(nc & 0xFFFF));
        wr16(cc->buf + 20, (uint16_t)((nc >> 16) & 0xFFFF));
        memcpy(cc->buf + 32, "..         ", 11);
        cc->buf[32 + 11] = 0x10;
        wr16(cc->buf + 32 + 26, (uint16_t)(dotdot & 0xFFFF));
        wr16(cc->buf + 32 + 20, (uint16_t)((dotdot >> 16) & 0xFFFF));
        cache_put(cc);
    }
    /* fill the parent entry (re-fetch: fat ops may have evicted the line) */
    c = cache_get(v->dev, elba); if (!c) goto md_undo;
    wr16(c->buf + eoff + 26, (uint16_t)(nc & 0xFFFF));            /* lo cluster */
    wr16(c->buf + eoff + 20, (uint16_t)((nc >> 16) & 0xFFFF));    /* hi cluster */
    wr32(c->buf + eoff + 28, 0);                                  /* dirs: size 0 */
    cache_put(c);
    cache_sync();
    cache_drop(v->dev);
    return 1;

    /* undo on any failure after the slot was stamped: delete the parent entry
     * and release the directory's cluster, so a full/failing disk leaks
     * neither a half-built dir nor a dangling name */
md_undo:
    {
        cline *ec = cache_get(v->dev, elba);
        if (ec) { ec->buf[eoff] = 0xE5; cache_put(ec); }
    }
    if (nc >= 2) fat_free_chain(v, nc);
    cache_sync();
    cache_drop(v->dev);
    return 0;
}

/* ---- public: rename ------------------------------------------------------- */
int uno_fat_rename(int vol, const char *path, const char *newname)
{
    uno_fat_seq_flush();   /* chains may move under the read cursor */
    fatvol *v; uint32_t pclus; int fixed; uint8_t leaf[11], new83[11];
    uint64_t elba, dlba; int eoff, doff; int i; cline *c;
    if (vol < 0 || vol >= g_nvol) return 0;
    v = &g_vol[vol];
    if (v->dev->write == 0) return 0;
    for (i = 0; newname[i]; i++)                      /* bare name, no path   */
        if (newname[i] == '\\' || newname[i] == '/') return 0;
    if (!pack83(newname, new83)) return 0;
    if (!resolve_parent(v, path, &pclus, &fixed, leaf)) return 0;
    if (!dir_find(v, pclus, fixed, leaf, &elba, &eoff)) return 0;
    if (dir_find(v, pclus, fixed, new83, &dlba, &doff)) return 0; /* taken    */
    c = cache_get(v->dev, elba); if (!c) return 0;
    memcpy(c->buf + eoff, new83, 11);
    cache_put(c);
    cache_sync(); cache_drop(v->dev);
    return 1;
}

/* ---- mkfs: format a region of a raw disk as FAT32 ------------------------
 * Ports the proven, mount-compatible layout of flash/UnoDisk.cs (the host
 * formatter mount_at() already reads).  Writes RAW via dev->write (NOT the fat
 * cache), because callers remount afterwards and uno_fat_remount() drops the
 * cache unflushed.  The region is [first_lba, first_lba+sectors); returns 1 on
 * success, 0 on failure (read-only device / too small / geometry).  Used by
 * unostorage_prepare_esp; unoautomate wraps it. */
static unsigned long long mkfs_clusters(unsigned long long vol, int spc,
                                        unsigned long long fatsz)
{
    long long data = (long long)vol - 32 - 2 * (long long)fatsz;   /* RESERVED=32, NUM_FATS=2 */
    return data <= 0 ? 0 : (unsigned long long)data / (unsigned)spc;
}
static unsigned long long mkfs_fatsize(unsigned long long vol, int spc)
{
    unsigned long long lo = 1, hi = vol / 2 + 1;      /* smallest FAT addressing every cluster */
    while (lo < hi) {
        unsigned long long mid = (lo + hi) / 2;
        if (mid * (SECT / 4) >= mkfs_clusters(vol, spc, mid) + 2) hi = mid; else lo = mid + 1;
    }
    return lo;
}
static int mkfs_spc(unsigned long long vol)
{
    int spc = vol <= 532480ULL ? 1 : vol <= 16777216ULL ? 8
            : vol <= 33554432ULL ? 16 : vol <= 67108864ULL ? 32 : 64;
    while (spc > 1 && mkfs_clusters(vol, spc, mkfs_fatsize(vol, spc)) < 65525) spc /= 2;
    return spc;
}

int uno_fat_mkfs(uno_bdev *dev, unsigned long long first_lba,
                 unsigned long long sectors, const char *label)
{
    uint8_t sec[SECT], boot[SECT], fsi[SECT];
    unsigned long long fatsz, clusters, fat0, dataLba, lba;
    unsigned int serial;
    int spc, i, j;

    if (!dev || !dev->write || sectors < 65600ULL) return 0;
    spc      = mkfs_spc(sectors);
    fatsz    = mkfs_fatsize(sectors, spc);
    clusters = mkfs_clusters(sectors, spc, fatsz);
    if (clusters < 65525 || clusters > 0x0FFFFFF5ULL) return 0;    /* genuine FAT32 only */
    fat0    = first_lba + 32;                                      /* after reserved       */
    dataLba = fat0 + 2 * fatsz;                                    /* cluster 2            */

    /* 1. zero the reserved + FAT region so every unused cluster reads free.
     *
     * Batched, and it pets the watchdog. This used to issue ONE 512-byte write
     * per sector, which is fine on a stick but brutal on a whole-disk ESP: a
     * 500 GB FAT32 carries ~15.3 M clusters => ~119 000 FAT sectors per copy,
     * so ~238 000 single-sector writes. That blocks the shell's main loop for
     * minutes, and the debug freeze watchdog (20 s) reset the box mid-format -
     * leaving a disk whose GPT had been rewritten but whose volume was never
     * formatted, i.e. the old install erased and nothing bootable in its place.
     * Seen on the ZimaBlade 2026-07-28 when `install 1` targeted a 500 GB disk.
     *
     * Writing MKFS_ZSECS sectors per call cuts the call count by that factor,
     * and uno_dbg_heartbeat() keeps the watchdog satisfied however long the
     * rest takes (a no-op macro in production builds). */
    {
        static uint8_t zbuf[MKFS_ZSECS * SECT];   /* .bss - too big for the stack */
        unsigned long long n;
        memset(zbuf, 0, sizeof zbuf);
        for (lba = first_lba; lba < dataLba; lba += n) {
            n = dataLba - lba;
            if (n > MKFS_ZSECS) n = MKFS_ZSECS;
            if (!dev->write(dev, lba, (unsigned int)n, zbuf)) return 0;
            uno_dbg_heartbeat();
        }
        /* ...and cluster 2 (the empty root directory) */
        for (i = 0; i < spc; i += MKFS_ZSECS) {
            unsigned int c = (unsigned int)(spc - i);
            if (c > MKFS_ZSECS) c = MKFS_ZSECS;
            if (!dev->write(dev, dataLba + (unsigned)i, c, zbuf)) return 0;
        }
        uno_dbg_heartbeat();
    }
    memset(sec, 0, SECT);

    /* 2. FAT sector 0 of each copy: the three reserved entries (rest stays 0) */
    memset(sec, 0, SECT);
    wr32(sec + 0, 0x0FFFFFF8);      /* media descriptor / EOC        */
    wr32(sec + 4, 0x0FFFFFFF);      /* clean-shutdown, no hard error  */
    wr32(sec + 8, 0x0FFFFFFF);      /* cluster 2 (root) = EOC         */
    if (!dev->write(dev, fat0, 1, sec)) return 0;
    if (!dev->write(dev, fat0 + fatsz, 1, sec)) return 0;

    /* 3. boot sector (BPB) + FSInfo + their backups at +6/+7 */
    serial = (unsigned int)(sectors ^ (first_lba << 16) ^ 0x554E4F30u);   /* "UNO0" salt */
    memset(boot, 0, SECT);
    boot[0] = 0xEB; boot[1] = 0x58; boot[2] = 0x90;
    memcpy(boot + 3, "MSWIN4.1", 8);
    wr16(boot + 11, SECT);
    boot[13] = (uint8_t)spc;
    wr16(boot + 14, 32);            /* reserved sectors  */
    boot[16] = 2;                   /* num FATs          */
    wr16(boot + 17, 0);             /* root entries (0)  */
    wr16(boot + 19, 0);             /* tot16 (0)         */
    boot[21] = 0xF8;                /* media             */
    wr16(boot + 22, 0);             /* FATSz16 (0 => FAT32) */
    wr16(boot + 24, 63); wr16(boot + 26, 255);        /* CHS, cosmetic */
    wr32(boot + 28, (uint32_t)first_lba);             /* hidden sectors */
    wr32(boot + 32, (uint32_t)sectors);
    wr32(boot + 36, (uint32_t)fatsz);
    wr16(boot + 40, 0);             /* ExtFlags: mirrored */
    wr16(boot + 42, 0);             /* FSVer 0.0          */
    wr32(boot + 44, 2);             /* root cluster       */
    wr16(boot + 48, 1);             /* FSInfo sector      */
    wr16(boot + 50, 6);             /* backup boot sector */
    boot[64] = 0x80; boot[66] = 0x29;
    wr32(boot + 67, serial);
    for (i = 0; i < 11; i++) boot[71 + i] = ' ';      /* volume label, space-padded, upcased */
    for (i = 0, j = 0; label && label[i] && j < 11; i++) {
        char c = label[i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        boot[71 + j++] = (uint8_t)c;
    }
    memcpy(boot + 82, "FAT32   ", 8);
    boot[510] = 0x55; boot[511] = 0xAA;

    memset(fsi, 0, SECT);
    wr32(fsi + 0, 0x41615252);
    wr32(fsi + 484, 0x61417272);
    wr32(fsi + 488, (uint32_t)(clusters - 1));        /* free count (root uses 1)   */
    wr32(fsi + 492, 0xFFFFFFFF);                      /* next free: unknown         */
    fsi[510] = 0x55; fsi[511] = 0xAA;

    if (!dev->write(dev, first_lba + 0, 1, boot)) return 0;
    if (!dev->write(dev, first_lba + 1, 1, fsi))  return 0;
    if (!dev->write(dev, first_lba + 6, 1, boot)) return 0;
    if (!dev->write(dev, first_lba + 7, 1, fsi))  return 0;
    return 1;
}

/* ---- boot-time storage self-test (armed by a WRTEST.REQ file) ------------- */
int uno_fat_selftest(void)
{
    int vol, hit = 0;
    static unsigned char req[512], out[560];
    uno_fat_init();
    for (vol = 0; vol < g_nvol; vol++) {
        long n;
        if (g_vol[vol].dev->write == 0) continue;
        n = uno_fat_read(vol, "WRTEST.REQ", req, (long)sizeof req - 1);
        if (n < 0) continue;
        if (n > (long)sizeof req - 1) n = (long)sizeof req - 1;
        {   /* out = "<req text>[native-fat-rw]" */
            int i, k = 0;
            for (i = 0; i < n && k < (int)sizeof out - 20; i++) out[k++] = req[i];
            { const char *tag = "[native-fat-rw]"; int j; for (j = 0; tag[j]; j++) out[k++] = (unsigned char)tag[j]; }
            if (uno_fat_write(vol, "WRTEST.OK", out, k)) {
                uno_fat_delete(vol, "WRTEST.REQ");
                hit++;
            }
        }
    }
    return hit;
}

/* ===========================================================================
 * FILES BY HANDLE (fat.h, "Files by handle"). Added 2026-11-27, step 3 of
 * docs/MAMMOTH-PORT-PLAN.md.
 *
 * Everything above addresses a file by path on every call and moves whole
 * files. A handle is what an editor of large files needs: positional reads
 * and writes anywhere in the file, a size that changes, truncation, and a
 * save that swaps a new file into place while the old one is still open.
 *
 * NODES AND HANDLES. All handles open on one file share one node: its size,
 * its first cluster, its cluster map, and where its directory entry is. A file
 * is identified by that entry's position (sector, offset), which FAT never
 * moves: nothing here compacts a directory. Two handles therefore always agree
 * on the file's length and contents.
 *
 * THE CLUSTER MAP. A seek used to walk the chain from the first cluster (a
 * million FAT reads near the end of a 4 GiB file). A node records every
 * FH_MAPSTEP-th cluster as the chain is walked, plus where the last access
 * ended, so a seek is one array index and at most FH_MAPSTEP-1 hops.
 *
 * REPLACING A FILE THAT IS OPEN. FAT has no inodes, so "the old bytes stay
 * readable through the open handle" has to be made: uno_fat_replace points the
 * target's directory entry at the new chain and ORPHANS the open node (its
 * entry position becomes 0). An orphan keeps its chain until its last handle
 * closes, then frees it. A crash in that window leaks the clusters and
 * corrupts nothing. Removing an open file does the same. So does the old
 * whole-file uno_fat_write over an open file.
 *
 * SIZES ON DISK are written at fsync and close, not on every write: a crash
 * mid-write leaves the old length (and possibly leaked clusters), which is the
 * safe direction.
 *
 * TASKS. A read or write from a task yields between clusters, like
 * uno_fat_read_at. Unlike that path it fails only if THIS file's chain shrank
 * (a truncate) or the volume was remounted while it was away: a handle knows
 * its own file, so a write elsewhere on the volume does not concern it.
 *
 * LONG NAMES are read: a path component matches a file's long name (case
 * folded) or its 8.3 name. A file is CREATED only under a valid 8.3 name until
 * long-name writing lands (plan step 5); replacing an existing long-named file
 * keeps its long name, since the target's own entry is reused.
 *
 * SIZE LIMIT: FAT32's, 4 GiB minus one byte. Offsets are 64-bit throughout so
 * the API does not change when exFAT arrives.
 * ======================================================================== */
#define FH_MAPSTEP 64u
#define FH_MAXSIZE 0xFFFFFFFFull


struct fnode {
    int       vol;
    unsigned long mgen;                     /* g_mount_gen when opened          */
    uint64_t  elba; int eoff;               /* the directory entry; elba 0 = an
                                               orphan (removed or replaced)      */
    uint32_t  first;                        /* first cluster, 0 = empty file    */
    uint64_t  size;
    int       dirty;                        /* entry's size/cluster need writing*/
    int       refs;
    int       temp;                         /* delete when the last handle goes */
    unsigned long gen;                      /* bumped when the chain shrinks    */
    uint32_t *map;                          /* map[i] = cluster at index i*STEP */
    uint32_t  nmap, capmap;
    uint32_t  cur_idx, cur_clus;            /* where the last walk ended        */
    struct fnode *next;
};
static struct fnode *g_nodes;

struct uno_fat_file { struct fnode *n; int mode; };

static uint64_t node_bpc(struct fnode *n) { return (uint64_t)g_vol[n->vol].sec_per_clus * SECT; }
static uint32_t clusters_for(struct fnode *n, uint64_t size)
{ uint64_t b = node_bpc(n); return (uint32_t)((size + b - 1) / b); }

static struct fnode *node_find(int vol, uint64_t elba, int eoff)
{
    struct fnode *n;
    if (!elba) return 0;
    for (n = g_nodes; n; n = n->next)
        if (n->vol == vol && n->elba == elba && n->eoff == eoff && n->mgen == g_mount_gen) return n;
    return 0;
}
static int node_alive(struct fnode *n) { return n->mgen == g_mount_gen; }

/* the entry no longer describes this node: write back nothing more to it,
 * and free the chain at the last close. Its size and cluster were last
 * written at sync; whatever was not synced is the orphan's alone. */
static void node_orphan(struct fnode *n) { n->elba = 0; n->temp = 0; n->dirty = 0; }

static void node_map_reset(struct fnode *n)
{
    n->nmap = 0; n->cur_idx = 0; n->cur_clus = 0;
    if (n->first >= 2) {
        if (!n->capmap) {
            n->map = (uint32_t *)malloc(16 * sizeof *n->map);
            n->capmap = n->map ? 16 : 0;
        }
        if (n->capmap) { n->map[0] = n->first; n->nmap = 1; }
    }
}

/* the cluster holding cluster-index `idx` of the file, or 0 past the end */
static uint32_t node_clus_at(struct fnode *n, uint32_t idx)
{
    fatvol *v = &g_vol[n->vol];
    uint32_t i, c, j;
    if (n->first < 2) return 0;
    if (!n->nmap) node_map_reset(n);
    /* nearest known point at or before idx: a map entry, or the cursor */
    j = idx / FH_MAPSTEP;
    if (n->nmap && j >= n->nmap) j = n->nmap - 1;
    if (n->nmap) { i = j * FH_MAPSTEP; c = n->map[j]; }
    else         { i = 0; c = n->first; }
    if (n->cur_clus && n->cur_idx <= idx && n->cur_idx > i) { i = n->cur_idx; c = n->cur_clus; }
    while (i < idx) {
        uint32_t nx = fat_get(v, c);
        if (nx < 2 || fat_eoc(v, nx) || nx >= v->clusters + 2) return 0;
        c = nx; i++;
        if (i % FH_MAPSTEP == 0 && i / FH_MAPSTEP == n->nmap) {
            if (n->nmap == n->capmap) {
                uint32_t nc = n->capmap ? n->capmap * 2 : 16;
                uint32_t *m = (uint32_t *)realloc(n->map, nc * sizeof *m);
                if (m) { n->map = m; n->capmap = nc; }
            }
            if (n->nmap < n->capmap) n->map[n->nmap++] = c;
        }
    }
    n->cur_idx = idx; n->cur_clus = c;
    return c;
}

long long uno_fat_free_bytes(int vol)
{
    fatvol *v; uint32_t c, end;
    long long n = 0;
    if (vol < 0 || vol >= g_nvol) return -1;
    v = &g_vol[vol];
    if (g_free_clus[vol] < 0) {
        end = v->clusters + 2;
        for (c = 2; c < end; c++) {
            if (fat_get(v, c) == 0) n++;
            if ((c & 0xFFFF) == 0) uno_dbg_heartbeat();
        }
        g_free_clus[vol] = n;
        v->fsi_dirty = 1;                           /* FSInfo can say it now  */
    }
    return g_free_clus[vol] * (long long)v->sec_per_clus * SECT;
}

/* release a chain no directory entry points at any more: now, unless an open
 * node still reads it (then that node frees it at its last close) */
static void chain_release(int vol, uint32_t first)
{
    struct fnode *n;
    if (first < 2) return;
    for (n = g_nodes; n; n = n->next)
        if (n->vol == vol && n->first == first && node_alive(n)) return;
    fat_free_chain(&g_vol[vol], first);
}

/* ---- the entry run: a short entry and the long-name entries before it ------ */
typedef struct {
    uint64_t lba; int off;                  /* the 8.3 entry                    */
    uint64_t run_lba; int run_off;          /* first LFN entry, or = lba/off    */
} dirloc;

static uint8_t lfn_sum(const uint8_t *e)
{
    uint8_t s = 0; int i;
    for (i = 0; i < 11; i++) s = (uint8_t)(((s & 1) << 7) + (s >> 1) + e[i]);
    return s;
}

/* UTF-8 -> UTF-16; returns units written (cap units max), -1 on bad input */
static int utf8_to16(const char *s, uint16_t *out, int cap)
{
    int n = 0;
    while (*s) {
        uint32_t c = (uint8_t)*s++;
        int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        if (c >= 0x80 && c < 0xC0) return -1;
        if (more) c &= (0x3F >> more);
        while (more--) {
            if (((uint8_t)*s & 0xC0) != 0x80) return -1;
            c = (c << 6) | ((uint8_t)*s++ & 0x3F);
        }
        if (c >= 0x10000) {
            if (n + 2 > cap) return -1;
            c -= 0x10000;
            out[n++] = (uint16_t)(0xD800 + (c >> 10));
            out[n++] = (uint16_t)(0xDC00 + (c & 0x3FF));
        } else {
            if (n + 1 > cap) return -1;
            out[n++] = (uint16_t)c;
        }
    }
    return n;
}

/* UTF-16 -> UTF-8 into out[cap], NUL-terminated; returns bytes */
static int utf16_to8(const uint16_t *u, int n, char *out, int cap)
{
    int i, o = 0;
    for (i = 0; i < n; i++) {
        uint32_t c = u[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && u[i + 1] >= 0xDC00 && u[i + 1] < 0xE000)
            { c = 0x10000 + ((c - 0xD800) << 10) + (u[i + 1] - 0xDC00); i++; }
        if (c < 0x80)         { if (o + 1 >= cap) break; out[o++] = (char)c; }
        else if (c < 0x800)   { if (o + 2 >= cap) break; out[o++] = (char)(0xC0 | (c >> 6)); out[o++] = (char)(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) { if (o + 3 >= cap) break; out[o++] = (char)(0xE0 | (c >> 12));
                                out[o++] = (char)(0x80 | ((c >> 6) & 0x3F)); out[o++] = (char)(0x80 | (c & 0x3F)); }
        else                  { if (o + 4 >= cap) break; out[o++] = (char)(0xF0 | (c >> 18));
                                out[o++] = (char)(0x80 | ((c >> 12) & 0x3F));
                                out[o++] = (char)(0x80 | ((c >> 6) & 0x3F)); out[o++] = (char)(0x80 | (c & 0x3F)); }
    }
    out[o] = 0;
    return o;
}

/* case folding for name comparison: ASCII plus Latin-1, Greek and Cyrillic
 * (what pc64_libc's towlower covers; repeated here so this file stays free of
 * that dependency for its host test) */
static uint16_t fold16(uint16_t c)
{
    if (c >= 'A' && c <= 'Z') return (uint16_t)(c + 32);
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return (uint16_t)(c + 32);
    if (c >= 0x391 && c <= 0x3AB && c != 0x3A2) return (uint16_t)(c + 32);
    if (c >= 0x410 && c <= 0x42F) return (uint16_t)(c + 32);
    if (c >= 0x400 && c <= 0x40F) return (uint16_t)(c + 80);
    if (c >= 0x100 && c <= 0x17F && !(c & 1) && c != 0x130 && c != 0x138) return (uint16_t)(c + 1);
    return c;
}

/* One step of a directory walk that understands long names. Feed it every
 * 32-byte entry in order; it returns 1 at a short entry that ends a VALID
 * long-name run (*lfn / *nlfn filled), 0 otherwise. */
typedef struct {
    uint16_t name[260];
    int      total, seen;                   /* LFN parts expected / mask seen  */
    uint8_t  sum;
    uint64_t run_lba; int run_off;
} lfnacc;

static void lfn_reset(lfnacc *a) { a->total = 0; a->seen = 0; }

static void lfn_feed(lfnacc *a, const uint8_t *e, uint64_t lba, int off)
{
    static const int pos[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
    int seq = e[0] & 0x1F, k;
    if (e[0] == 0xE5 || seq < 1 || seq > 20) { lfn_reset(a); return; }
    if (e[0] & 0x40) {                      /* the last part, stored first     */
        a->total = seq; a->seen = 0; a->sum = e[13];
        a->run_lba = lba; a->run_off = off;
        for (k = 0; k < 260; k++) a->name[k] = 0;
    } else if (!a->total || e[13] != a->sum || seq >= a->total + 1) { lfn_reset(a); return; }
    for (k = 0; k < 13; k++) {
        int at = (seq - 1) * 13 + k;
        if (at < 259) a->name[at] = (uint16_t)rd16(e + pos[k]);
    }
    a->seen |= 1 << (seq - 1);
}

/* at a short entry: the long name it carries, if the run is whole */
static int lfn_take(lfnacc *a, const uint8_t *e, uint16_t *out, int *nout)
{
    int n = 0, ok = a->total && a->seen == (1 << a->total) - 1 && a->sum == lfn_sum(e);
    if (ok) {
        while (n < a->total * 13 && n < 259 && a->name[n] && a->name[n] != 0xFFFF) { out[n] = a->name[n]; n++; }
        *nout = n;
    }
    lfn_reset(a);
    return ok;
}

/* the 8.3 name as displayed: lower-cased where the NT case bits say so */
static int short_display(const uint8_t *e, char *out)
{
    int i, k = 0, lowbase = e[12] & 0x08, lowext = e[12] & 0x10;
    for (i = 0; i < 8 && e[i] != ' '; i++) {
        char c = (char)(i == 0 && e[0] == 0x05 ? 0xE5 : e[i]);
        out[k++] = (lowbase && c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    }
    if (e[8] != ' ') {
        out[k++] = '.';
        for (i = 8; i < 11 && e[i] != ' '; i++)
            out[k++] = (lowext && e[i] >= 'A' && e[i] <= 'Z') ? (char)(e[i] + 32) : (char)e[i];
    }
    out[k] = 0;
    return k;
}

static int name_eq16(const uint16_t *a, int na, const uint16_t *b, int nb)
{
    int i;
    if (na != nb) return 0;
    for (i = 0; i < na; i++) if (fold16(a[i]) != fold16(b[i])) return 0;
    return 1;
}

/* find `name` (UTF-8, long or 8.3) in a directory */
static int dir_find_any(fatvol *v, uint32_t start_clus, int fixed, const char *name, dirloc *out)
{
    uint16_t want[260], got[260];
    int nwant = utf8_to16(name, want, 259), ngot;
    lfnacc acc;
    dircur d;
    if (nwant <= 0) return 0;
    lfn_reset(&acc);
    dir_open(&d, v, start_clus, fixed);
    if (d.bad) return 0;
    do {
        cline *c = cache_get(v->dev, d.lba);
        int i;
        if (!c) return 0;
        for (i = 0; i < SECT; i += 32) {
            const uint8_t *e = c->buf + i;
            if (e[0] == 0x00) return 0;
            if (e[0] == 0xE5) { lfn_reset(&acc); continue; }
            if ((e[11] & 0x3F) == 0x0F) { lfn_feed(&acc, e, d.lba, i); continue; }
            if (e[11] & 0x08) { lfn_reset(&acc); continue; }
            {
                char sd[13]; uint16_t s16[13]; int ns, hit = 0;
                uint64_t rl = acc.total ? acc.run_lba : d.lba;
                int ro = acc.total ? acc.run_off : i;
                if (lfn_take(&acc, e, got, &ngot) && name_eq16(want, nwant, got, ngot)) hit = 1;
                if (!hit) {
                    ns = short_display(e, sd);
                    { int k; for (k = 0; k < ns; k++) s16[k] = (uint8_t)sd[k]; }
                    if (name_eq16(want, nwant, s16, ns)) hit = 1;
                }
                if (hit) {
                    out->lba = d.lba; out->off = i;
                    if (rl == d.lba && ro == i) { out->run_lba = d.lba; out->run_off = i; }
                    else { out->run_lba = rl; out->run_off = ro; }
                    return 1;
                }
            }
        }
    } while (dir_next(&d));
    return 0;
}

/* walk a path whose components may be long names; fills the parent directory
 * and copies the leaf component out. "." and ".." are refused, as above. */
static int resolve_any(fatvol *v, const char *path, uint32_t *pclus, int *pfixed,
                       char *leaf, int leafcap)
{
    const char *seg = path;
    uint32_t clus = v->fat32 ? v->root_clus : 0;
    int fx = v->fat32 ? 0 : 1;
    while (*seg == '\\' || *seg == '/') seg++;
    if (!*seg) return 0;
    for (;;) {
        const char *slash = seg;
        char part[256]; int pl = 0;
        while (*slash && *slash != '\\' && *slash != '/') slash++;
        while (seg < slash) { if (pl >= 255) return 0; part[pl++] = *seg++; }
        part[pl] = 0;
        if (!pl || (part[0] == '.' && (part[1] == 0 || (part[1] == '.' && part[2] == 0)))) return 0;
        if (!*slash || !slash[1]) {
            if (pl >= leafcap) return 0;
            memcpy(leaf, part, (size_t)pl + 1);
            *pclus = clus; *pfixed = fx;
            return 1;
        }
        {
            dirloc L; cline *c;
            if (!dir_find_any(v, clus, fx, part, &L)) return 0;
            c = cache_get(v->dev, L.lba);
            if (!c || !(c->buf[L.off + 11] & 0x10)) return 0;
            clus = ((uint32_t)rd16(c->buf + L.off + 20) << 16) | rd16(c->buf + L.off + 26);
            if (clus < 2) return 0;
            fx = 0;
        }
        seg = slash + 1;
    }
}

/* is `name` exactly a valid 8.3 name (no truncation, legal characters)? */
static int strict83(const char *n, uint8_t out[11])
{
    int i = 0, b = 0, x = 0;
    static const char bad[] = "\"*+,/:;<=>?[\\]|";
    memset(out, ' ', 11);
    if (!n[0] || n[0] == '.') return 0;
    for (; n[i] && n[i] != '.'; i++) {
        char c = n[i];
        if (b == 8 || (unsigned char)c <= ' ' || (unsigned char)c >= 0x7F || strchr(bad, c)) return 0;
        out[b++] = (uint8_t)((c >= 'a' && c <= 'z') ? c - 32 : c);
    }
    if (n[i] == '.') {
        for (i++; n[i]; i++) {
            char c = n[i];
            if (x == 3 || c == '.' || (unsigned char)c <= ' ' || (unsigned char)c >= 0x7F || strchr(bad, c)) return 0;
            out[8 + x++] = (uint8_t)((c >= 'a' && c <= 'z') ? c - 32 : c);
        }
    }
    if (out[0] == 0xE5) out[0] = 0x05;
    return b > 0;
}

/* mark an entry run deleted: its long-name entries and the 8.3 entry */
static void dir_delete_run(fatvol *v, uint32_t pclus, int fixed, const dirloc *L)
{
    dircur d; int started = 0;
    dir_open(&d, v, pclus, fixed);
    if (d.bad) return;
    do {
        cline *c; int i;
        if (!started && d.lba != L->run_lba) continue;
        c = cache_get(v->dev, d.lba);
        if (!c) return;
        for (i = 0; i < SECT; i += 32) {
            if (!started) { if (d.lba == L->run_lba && i == L->run_off) started = 1; else continue; }
            c->buf[i] = 0xE5; cache_put(c);
            if (d.lba == L->lba && i == L->off) return;
        }
    } while (dir_next(&d));
}

/* ---- creating an entry, long names included ---------------------------------
 * (Docs/MAMMOTH-PORT-PLAN.md 4.2, step two.) A name that is a clean 8.3 name
 * in one case gets a single short entry, lower-case flagged with the NT case
 * bits when it was typed in lower case, as Windows writes it. Anything else
 * gets the long name in a run of LFN entries ahead of a generated short alias
 * (NAME~N.EXT, the first N no entry in the folder already uses), with the
 * alias's checksum in every LFN entry - the layout every FAT reader expects.
 * The run needs consecutive free slots; a folder without enough grows by a
 * cluster (FAT16's fixed root cannot, and then the create fails). */
static int name_needs_lfn(const char *name, uint8_t n83[11], uint8_t *ntcase)
{
    int i, up = 0, lo = 0, dot = -1;
    const char *ext;
    *ntcase = 0;
    if (!strict83(name, n83)) return 1;
    for (i = 0; name[i]; i++) if (name[i] == '.') dot = i;
    for (i = 0; name[i] && i != dot; i++) { if (name[i] >= 'a' && name[i] <= 'z') lo |= 1; if (name[i] >= 'A' && name[i] <= 'Z') up |= 1; }
    if (lo && up) return 1;                         /* MixedCase: keep it exactly */
    if (lo) *ntcase |= 0x08;
    lo = up = 0;
    ext = dot >= 0 ? name + dot + 1 : "";
    for (i = 0; ext[i]; i++) { if (ext[i] >= 'a' && ext[i] <= 'z') lo = 1; if (ext[i] >= 'A' && ext[i] <= 'Z') up = 1; }
    if (lo && up) return 1;
    if (lo) *ntcase |= 0x10;
    return 0;
}

/* the basis of a short alias: upper case, legal characters, 6 + ~N + 3 */
static void alias_for(const char *name, unsigned n, uint8_t out[11])
{
    static const char bad[] = "\"*+,/:;<=>?[\\]|";
    const char *dot = strrchr(name, '.');
    char base[9], tail[8];
    int b = 0, i, t;
    memset(out, ' ', 11);
    for (i = 0; name[i] && (dot == 0 || name + i < dot) && b < 8; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c == ' ' || c == '.') continue;
        if (c >= 'a' && c <= 'z') c = (unsigned char)(c - 32);
        if (c < 0x20 || c >= 0x7F || strchr(bad, c)) c = '_';
        base[b++] = (char)c;
    }
    if (!b) base[b++] = '_';
    {   char d[8]; int k = 0;
        do { d[k++] = (char)('0' + n % 10); n /= 10; } while (n && k < 7);
        tail[0] = '~'; t = 1;
        while (k) tail[t++] = d[--k];
        tail[t] = 0; }
    if (b > 8 - t) b = 8 - t;
    for (i = 0; i < b; i++) out[i] = (uint8_t)base[i];
    for (i = 0; i < t; i++) out[b + i] = (uint8_t)tail[i];
    if (dot && dot[1]) {
        int e = 0;
        for (i = 1; dot[i] && e < 3; i++) {
            unsigned char c = (unsigned char)dot[i];
            if (c == ' ' || c == '.') continue;
            if (c >= 'a' && c <= 'z') c = (unsigned char)(c - 32);
            if (c < 0x20 || c >= 0x7F || strchr(bad, c)) c = '_';
            out[8 + e++] = c;
        }
    }
}

/* n consecutive free slots; pos[] gets their (lba, off). 0 if none and the
 * directory cannot grow. */
static int dir_alloc_run(fatvol *v, uint32_t pclus, int fixed, int n,
                         uint64_t *lbas, int *offs)
{
    dircur d;
    int have = 0, ended = 0;
    dir_open(&d, v, pclus, fixed);
    if (d.bad) return 0;
    for (;;) {
        cline *c = cache_get(v->dev, d.lba);
        int i;
        if (!c) return 0;
        for (i = 0; i < SECT; i += 32) {
            uint8_t b0 = c->buf[i];
            if (ended || b0 == 0x00 || b0 == 0xE5) {
                if (b0 == 0x00) ended = 1;
                lbas[have] = d.lba; offs[have] = i;
                if (++have == n) return 1;
            } else have = 0;
        }
        if (!dir_next(&d)) break;
    }
    /* out of room: a FAT32 folder (or any subfolder) grows by a cluster */
    if (fixed) return 0;
    {
        uint32_t nc = fat_alloc(v), s, k;
        if (!nc) return 0;
        fat_set(v, d.clus, nc);
        for (s = 0; s < v->sec_per_clus; s++) {
            cline *cc = cache_get(v->dev, clus_lba(v, nc) + s);
            if (!cc) return 0;
            memset(cc->buf, 0, SECT); cache_put(cc);
        }
        for (k = 0; have < n && k < v->sec_per_clus * (SECT / 32); k++) {
            lbas[have] = clus_lba(v, nc) + k / (SECT / 32);
            offs[have] = (int)(k % (SECT / 32)) * 32;
            have++;
        }
        return have == n;
    }
}

/* create a new (empty) entry for `name` in a folder; fills *L. attr 0x20 file
 * or 0x10 folder. The caller has made sure the name is not taken. */
static int dir_create_named(fatvol *v, uint32_t pclus, int fixed, const char *name,
                            uint8_t attr, dirloc *L)
{
    uint8_t n83[11], ntcase = 0, sum;
    uint16_t u[260];
    uint64_t lbas[21]; int offs[21];
    int nu = 0, nl = 0, k;
    if (!name_needs_lfn(name, n83, &ntcase)) {
        uint64_t el; int eo;
        if (dir_find(v, pclus, fixed, n83, &el, &eo)) return 0;   /* alias clash */
    } else {
        unsigned tries;
        nu = utf8_to16(name, u, 255);
        if (nu <= 0) return 0;
        for (tries = 1; tries < 1000000; tries++) {
            uint64_t el; int eo;
            alias_for(name, tries, n83);
            if (!dir_find(v, pclus, fixed, n83, &el, &eo)) break;
        }
        if (tries >= 1000000) return 0;
        ntcase = 0;
        nl = (nu + 12) / 13;
    }
    if (!dir_alloc_run(v, pclus, fixed, nl + 1, lbas, offs)) return 0;
    sum = lfn_sum(n83);
    for (k = 0; k < nl; k++) {                      /* the last part comes first */
        static const int pos[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
        int seq = nl - k, j;
        cline *c = cache_get(v->dev, lbas[k]);
        uint8_t *e;
        if (!c) return 0;
        e = c->buf + offs[k];
        memset(e, 0, 32);
        e[0] = (uint8_t)(seq | (k == 0 ? 0x40 : 0));
        e[11] = 0x0F; e[13] = sum;
        for (j = 0; j < 13; j++) {
            int at = (seq - 1) * 13 + j;
            uint16_t ch = at < nu ? u[at] : at == nu ? 0x0000 : 0xFFFF;
            wr16(e + pos[j], ch);
        }
        cache_put(c);
    }
    {
        cline *c = cache_get(v->dev, lbas[nl]);
        uint8_t *e;
        if (!c) return 0;
        e = c->buf + offs[nl];
        memset(e, 0, 32);
        memcpy(e, n83, 11);
        e[11] = attr; e[12] = ntcase;
        cache_put(c);
    }
    L->lba = lbas[nl]; L->off = offs[nl];
    L->run_lba = lbas[0]; L->run_off = offs[0];
    cache_sync();
    return 1;
}

static void entry_read(fatvol *v, uint64_t lba, int off, uint32_t *first, uint64_t *size, int *isdir)
{
    cline *c = cache_get(v->dev, lba);
    if (!c) { *first = 0; *size = 0; if (isdir) *isdir = 0; return; }
    *first = ((uint32_t)rd16(c->buf + off + 20) << 16) | rd16(c->buf + off + 26);
    *size  = rd32(c->buf + off + 28);
    if (isdir) *isdir = (c->buf[off + 11] & 0x10) != 0;
}

static int entry_write(fatvol *v, uint64_t lba, int off, uint32_t first, uint64_t size)
{
    cline *c = cache_get(v->dev, lba);
    if (!c) return 0;
    wr16(c->buf + off + 26, (uint16_t)(first & 0xFFFF));
    wr16(c->buf + off + 20, (uint16_t)(first >> 16));
    wr32(c->buf + off + 28, (uint32_t)size);
    c->buf[off + 11] |= 0x20;                       /* archive: it changed     */
    cache_put(c);
    return 1;
}

static int node_sync(struct fnode *n)
{
    if (!node_alive(n)) return 0;
    if (n->dirty && n->elba) {
        if (!entry_write(&g_vol[n->vol], n->elba, n->eoff, n->first, n->size)) return 0;
        n->dirty = 0;
    }
    cache_sync();
    return 1;
}

/* ---- open / close ------------------------------------------------------------ */
uno_fat_file *uno_fat_open(int vol, const char *path, int mode)
{
    fatvol *v; uint32_t pclus; int fixed;
    char leaf[256]; dirloc L;
    struct fnode *n; uno_fat_file *h;
    uint32_t first; uint64_t size; int isdir;
    int rw = (mode & UNO_FO_RDWR) != 0;
    if (vol < 0 || vol >= g_nvol) return 0;
    v = &g_vol[vol];
    if (rw && !v->dev->write) return 0;
    if (!resolve_any(v, path, &pclus, &fixed, leaf, sizeof leaf)) return 0;
    if (!dir_find_any(v, pclus, fixed, leaf, &L)) {
        if (!(rw && (mode & UNO_FO_CREATE))) return 0;
        if (!dir_create_named(v, pclus, fixed, leaf, 0x20, &L)) return 0;
    }
    entry_read(v, L.lba, L.off, &first, &size, &isdir);
    if (isdir) return 0;
    h = (uno_fat_file *)malloc(sizeof *h);
    if (!h) return 0;
    n = node_find(vol, L.lba, L.off);
    if (!n) {
        n = (struct fnode *)malloc(sizeof *n);
        if (!n) { free(h); return 0; }
        memset(n, 0, sizeof *n);
        n->vol = vol; n->mgen = g_mount_gen;
        n->elba = L.lba; n->eoff = L.off;
        n->first = first >= 2 && first < v->clusters + 2 ? first : 0;
        n->size = n->first ? size : 0;
        n->next = g_nodes; g_nodes = n;
    }
    n->refs++;
    if (mode & UNO_FO_TEMP) n->temp = 1;
    h->n = n; h->mode = mode;
    if (rw && (mode & UNO_FO_TRUNC) && n->size) uno_fat_ftruncate(h, 0);
    return h;
}

static void node_unlink(struct fnode *x)
{
    struct fnode **pp;
    for (pp = &g_nodes; *pp; pp = &(*pp)->next) if (*pp == x) { *pp = x->next; return; }
}

void uno_fat_close(uno_fat_file *h)
{
    struct fnode *n;
    if (!h) return;
    n = h->n;
    if (h->mode & UNO_FO_RDWR) node_sync(n);
    free(h);
    if (--n->refs > 0) return;
    node_unlink(n);
    if (node_alive(n)) {
        fatvol *v = &g_vol[n->vol];
        if (n->temp && n->elba) {
            /* delete-on-close: the entry first, then the chain */
            cline *c = cache_get(v->dev, n->elba);
            if (c) { c->buf[n->eoff] = 0xE5; cache_put(c); }
            n->elba = 0;
        }
        if (!n->elba && n->first >= 2) chain_release(n->vol, n->first);
        cache_sync();
    }
    free(n->map);
    free(n);
}

long long uno_fat_fsize(uno_fat_file *h) { return h && node_alive(h->n) ? (long long)h->n->size : -1; }
int uno_fat_fsync(uno_fat_file *h) { return h ? node_sync(h->n) : 0; }

/* ---- growing and shrinking the chain ------------------------------------------- */
static int node_set_clusters(struct fnode *n, uint32_t want)
{
    fatvol *v = &g_vol[n->vol];
    uint32_t have = n->first ? clusters_for(n, n->size) : 0;
    if (n->first && !have) have = 1;                /* a 0-byte file with a cluster */
    if (want > have) {
        uint32_t last = have ? node_clus_at(n, have - 1) : 0, k, firstnew = 0;
        if (have && !last) return 0;
        for (k = have; k < want; k++) {
            uint32_t c = fat_alloc(v);
            if (!c) {                                /* full: give back what we took */
                if (firstnew) {
                    if (last) fat_set(v, last, v->fat32 ? 0x0FFFFFFF : 0xFFFF);
                    else n->first = 0;
                    fat_free_chain(v, firstnew);
                }
                return 0;
            }
            if (!firstnew) firstnew = c;
            if (last) fat_set(v, last, c); else n->first = c;
            last = c;
            if ((k & 255) == 0) uno_dbg_heartbeat();
        }
        if (have == 0) node_map_reset(n);
        uno_fat_seq_flush();                        /* path-API caches are stale */
    } else if (want < have) {
        uno_fat_seq_flush();
        if (want == 0) {
            uint32_t f = n->first;
            n->first = 0;
            chain_release(n->vol, f);               /* nobody else holds f: n is
                                                       the only node on it      */
        } else {
            uint32_t keep = node_clus_at(n, want - 1), rest;
            if (!keep) return 0;
            rest = fat_get(v, keep);
            fat_set(v, keep, v->fat32 ? 0x0FFFFFFF : 0xFFFF);
            if (rest >= 2 && !fat_eoc(v, rest)) fat_free_chain(v, rest);
        }
        n->gen++;                                   /* a paused reader must notice */
        if (n->nmap > (want + FH_MAPSTEP - 1) / FH_MAPSTEP) n->nmap = (want + FH_MAPSTEP - 1) / FH_MAPSTEP;
        if (!n->nmap && n->first) node_map_reset(n);
        n->cur_idx = 0; n->cur_clus = 0;
    }
    return 1;
}

/* ---- the data path ---------------------------------------------------------------
 * One loop for reads and writes. Per cluster: a whole-sector run goes to the
 * device in one transaction through the aligned staging buffer (consecutive
 * clusters coalesce on reads); a partial sector goes through the sector
 * cache. `zero` writes zeros instead of buf (filling a gap). */
static long long node_io(struct fnode *n, uint64_t off, unsigned char *buf,
                         uint64_t len, int write, int zero)
{
    fatvol *v = &g_vol[n->vol];
    uint64_t bpc = node_bpc(n), done = 0;
    while (done < len) {
        uint32_t idx = (uint32_t)((off + done) / bpc), c;
        uint64_t in = (off + done) % bpc;
        uint32_t s = (uint32_t)(in / SECT), b = (uint32_t)(in % SECT);
#ifdef UNO_UUI
        if (uno_task_self()) {                      /* see the header: a yield point */
            unsigned long g = n->gen;
            uno_task_checkpoint();
            if (g != n->gen || !node_alive(n)) return -1;
        }
#endif
        c = node_clus_at(n, idx);
        if (!c) return done ? (long long)done : -1;
        while (s < v->sec_per_clus && done < len) {
            uint64_t want = len - done;
            if (b == 0 && want >= 2 * SECT) {
                uint32_t nsec = v->sec_per_clus - s, ncl = 1, last = c;
                if ((uint64_t)nsec * SECT > want) nsec = (uint32_t)(want / SECT);
                if (s == 0 && nsec == v->sec_per_clus) {
                    /* contiguous clusters: one larger transfer, either way.
                     * Writes matter most: a cluster at a time is 8 sectors on
                     * a 4 KB-cluster volume, and a big save crawled at that */
                    uint32_t maxcl = FAT_BULK_SEC / v->sec_per_clus;
                    while (ncl < maxcl && (uint64_t)(ncl + 1) * bpc <= want) {
                        uint32_t nx = fat_get(v, last);
                        if (nx != last + 1) break;
                        last = nx; ncl++;
                    }
                    nsec = ncl * v->sec_per_clus;
                }
                if (nsec > FAT_BULK_SEC) nsec = FAT_BULK_SEC;
                if (nsec >= 2) {
                    uint64_t lba = clus_lba(v, c) + s;
                    size_t bytes = (size_t)nsec * SECT;
                    if (write) {
                        if (zero) memset(g_bulk, 0, bytes); else memcpy(g_bulk, buf + done, bytes);
                        if (!v->dev->write(v->dev, lba, nsec, g_bulk)) return done ? (long long)done : -1;
                        cache_invalidate_range(v->dev, lba, nsec);
                    } else {
                        cache_flush_range(v->dev, lba, nsec);
                        if (!v->dev->read(v->dev, lba, nsec, g_bulk)) return done ? (long long)done : -1;
                        memcpy(buf + done, g_bulk, bytes);
                    }
                    done += bytes;
                    if (ncl > 1) {                  /* the run crossed clusters */
                        n->cur_idx = idx + ncl - 1; n->cur_clus = last;
                        break;
                    }
                    s += nsec;
                    continue;
                }
            }
            {
                cline *cc = cache_get(v->dev, clus_lba(v, c) + s);
                uint64_t k = SECT - b;
                if (k > want) k = want;
                if (!cc) return done ? (long long)done : -1;
                if (write) {
                    if (zero) memset(cc->buf + b, 0, (size_t)k); else memcpy(cc->buf + b, buf + done, (size_t)k);
                    cache_put(cc);
                } else memcpy(buf + done, cc->buf + b, (size_t)k);
                done += k;
                b = 0; s++;
            }
        }
    }
    return (long long)done;
}

long uno_fat_pread(uno_fat_file *h, unsigned long long off, void *buf, long len)
{
    struct fnode *n;
    long long r;
    if (!h || len < 0) return -1;
    n = h->n;
    if (!node_alive(n)) return -1;
    if (off >= n->size || !len) return 0;
    if ((unsigned long long)len > n->size - off) len = (long)(n->size - off);
    r = node_io(n, off, (unsigned char *)buf, (uint64_t)len, 0, 0);
    return (long)r;
}

/* grow to `size`, zero-filling [old size, size) */
static int node_grow(struct fnode *n, uint64_t size)
{
    uint64_t old = n->size;
    if (size <= old) return 1;
    if (size > FH_MAXSIZE) return 0;
    if (!node_set_clusters(n, clusters_for(n, size))) return 0;
    n->size = size; n->dirty = 1;
    if (node_io(n, old, 0, size - old, 1, 1) != (long long)(size - old)) return 0;
    return 1;
}

long uno_fat_pwrite(uno_fat_file *h, unsigned long long off, const void *buf, long len)
{
    struct fnode *n;
    long long r;
    if (!h || len < 0 || !(h->mode & UNO_FO_RDWR)) return -1;
    n = h->n;
    if (!node_alive(n)) return -1;
    if (!len) return 0;
    if (off + (unsigned long long)len > FH_MAXSIZE) return -1;   /* FAT32's limit */
    if (off > n->size && !node_grow(n, off)) return -1;
    if (off + (unsigned long long)len > n->size) {
        if (!node_set_clusters(n, clusters_for(n, off + (unsigned long long)len))) return -1;
        n->size = off + (unsigned long long)len; n->dirty = 1;
    }
    r = node_io(n, off, (unsigned char *)buf, (uint64_t)len, 1, 0);
    return (long)r;
}

int uno_fat_ftruncate(uno_fat_file *h, unsigned long long size)
{
    struct fnode *n;
    if (!h || !(h->mode & UNO_FO_RDWR)) return 0;
    n = h->n;
    if (!node_alive(n) || size > FH_MAXSIZE) return 0;
    if (size > n->size) return node_grow(n, size);
    if (size == n->size) return 1;
    if (!node_set_clusters(n, clusters_for(n, size))) return 0;
    n->size = size; n->dirty = 1;
    return 1;
}

/* ---- replace / remove / the directory iterator ------------------------------------ */
int uno_fat_remove(int vol, const char *path)
{
    fatvol *v; uint32_t pclus, first; int fixed, isdir;
    char leaf[256]; dirloc L; uint64_t size;
    struct fnode *n;
    if (vol < 0 || vol >= g_nvol) return 0;
    v = &g_vol[vol];
    if (!v->dev->write) return 0;
    if (!resolve_any(v, path, &pclus, &fixed, leaf, sizeof leaf)) return 0;
    if (!dir_find_any(v, pclus, fixed, leaf, &L)) return 0;
    entry_read(v, L.lba, L.off, &first, &size, &isdir);
    if (isdir) return 0;
    uno_fat_seq_flush();
    n = node_find(vol, L.lba, L.off);
    dir_delete_run(v, pclus, fixed, &L);
    if (n) node_orphan(n);                          /* the node frees it   */
    else if (first >= 2) chain_release(vol, first);
    cache_sync();
    return 1;
}

int uno_fat_replace(int vol, const char *from, const char *to)
{
    fatvol *v; uint32_t sp, tp, sfirst, tfirst; int sfx, tfx, sdir, tdir;
    char sleaf[256], tleaf[256]; dirloc S, T; uint64_t ssize, tsize;
    struct fnode *sn, *tn;
    if (vol < 0 || vol >= g_nvol) return 0;
    v = &g_vol[vol];
    if (!v->dev->write) return 0;
    if (!resolve_any(v, from, &sp, &sfx, sleaf, sizeof sleaf)) return 0;
    if (!dir_find_any(v, sp, sfx, sleaf, &S)) return 0;
    if (!resolve_any(v, to, &tp, &tfx, tleaf, sizeof tleaf)) return 0;
    sn = node_find(vol, S.lba, S.off);
    if (sn) node_sync(sn);                          /* the entry is what moves */
    entry_read(v, S.lba, S.off, &sfirst, &ssize, &sdir);
    if (sdir) return 0;
    uno_fat_seq_flush();
    if (!dir_find_any(v, tp, tfx, tleaf, &T)) {
        /* no target: a move, to a name of its own (long or 8.3). The new
         * entry takes the old one's attributes, times, chain and size. */
        cline *c, *sc; uint8_t ent[32];
        sc = cache_get(v->dev, S.lba); if (!sc) return 0;
        memcpy(ent, sc->buf + S.off, 32);
        if (!dir_create_named(v, tp, tfx, tleaf, ent[11], &T)) return 0;
        c = cache_get(v->dev, T.lba); if (!c) return 0;
        c->buf[T.off + 11] = ent[11];
        memcpy(c->buf + T.off + 13, ent + 13, 19);
        cache_put(c);
        dir_delete_run(v, sp, sfx, &S);
        if (sn) { sn->elba = T.lba; sn->eoff = T.off; sn->temp = 0; }
        cache_sync();
        return 1;
    }
    if (T.lba == S.lba && T.off == S.off) return 1;   /* the same file          */
    entry_read(v, T.lba, T.off, &tfirst, &tsize, &tdir);
    if (tdir) return 0;
    tn = node_find(vol, T.lba, T.off);
    /* the target's entry (and so its long name) now describes the source */
    if (!entry_write(v, T.lba, T.off, sfirst, ssize)) return 0;
    dir_delete_run(v, sp, sfx, &S);
    if (sn) { sn->elba = T.lba; sn->eoff = T.off; sn->temp = 0; }
    if (tn) node_orphan(tn);                        /* its reads go on     */
    else if (tfirst >= 2 && tfirst != sfirst) chain_release(vol, tfirst);
    cache_sync();
    return 1;
}

struct uno_fat_dir {
    int vol;
    dircur d;
    int i, end;
    lfnacc acc;
};

uno_fat_dir *uno_fat_opendir(int vol, const char *path)
{
    fatvol *v; uint32_t clus; int fixed;
    uno_fat_dir *dh;
    if (vol < 0 || vol >= g_nvol) return 0;
    v = &g_vol[vol];
    if (!path || !path[0] || ((path[0] == '\\' || path[0] == '/') && !path[1])) {
        clus = v->fat32 ? v->root_clus : 0; fixed = v->fat32 ? 0 : 1;
    } else {
        uint32_t pclus; int pfx; char leaf[256]; dirloc L; cline *c;
        if (!resolve_any(v, path, &pclus, &pfx, leaf, sizeof leaf)) return 0;
        if (!dir_find_any(v, pclus, pfx, leaf, &L)) return 0;
        c = cache_get(v->dev, L.lba);
        if (!c || !(c->buf[L.off + 11] & 0x10)) return 0;
        clus = ((uint32_t)rd16(c->buf + L.off + 20) << 16) | rd16(c->buf + L.off + 26);
        if (clus < 2) return 0;
        fixed = 0;
    }
    dh = (uno_fat_dir *)malloc(sizeof *dh);
    if (!dh) return 0;
    memset(dh, 0, sizeof *dh);
    dh->vol = vol;
    dir_open(&dh->d, v, clus, fixed);
    if (dh->d.bad) dh->end = 1;
    lfn_reset(&dh->acc);
    return dh;
}

/* DOS date/time -> seconds since 1970 (UTC, as the FAT stamp is taken) */
static unsigned dos_time(const uint8_t *e)
{
    unsigned t = rd16(e + 22), d = rd16(e + 24);
    int y = 1980 + (int)(d >> 9), m = (int)((d >> 5) & 15), dd = (int)(d & 31);
    long long days;
    if (!d || m < 1 || m > 12 || dd < 1) return 0;
    y -= m <= 2;
    {   long long era = (y >= 0 ? y : y - 399) / 400, yoe = y - era * 400;
        long long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + dd - 1;
        days = era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468; }
    return (unsigned)(days * 86400 + (t >> 11) * 3600 + ((t >> 5) & 63) * 60 + (t & 31) * 2);
}

int uno_fat_readdir(uno_fat_dir *dh, uno_fat_dirent *out)
{
    fatvol *v;
    if (!dh || dh->end) return 0;
    v = &g_vol[dh->vol];
    for (;;) {
        cline *c;
        if (dh->i >= SECT) {
            if (!dir_next(&dh->d)) { dh->end = 1; return 0; }
            dh->i = 0;
        }
        c = cache_get(v->dev, dh->d.lba);
        if (!c) { dh->end = 1; return 0; }
        for (; dh->i < SECT; dh->i += 32) {
            const uint8_t *e = c->buf + dh->i;
            uint16_t ln[260]; int nl;
            if (e[0] == 0x00) { dh->end = 1; return 0; }
            if (e[0] == 0xE5) { lfn_reset(&dh->acc); continue; }
            if ((e[11] & 0x3F) == 0x0F) { lfn_feed(&dh->acc, e, dh->d.lba, dh->i); continue; }
            if (e[11] & 0x08) { lfn_reset(&dh->acc); continue; }
            if (e[0] == '.' && (e[1] == ' ' || (e[1] == '.' && e[2] == ' '))) { lfn_reset(&dh->acc); continue; }
            if (lfn_take(&dh->acc, e, ln, &nl)) utf16_to8(ln, nl, out->name, sizeof out->name);
            else short_display(e, out->name);
            out->is_dir = (e[11] & 0x10) != 0;
            out->size = out->is_dir ? 0 : rd32(e + 28);
            out->mtime = dos_time(e);
            dh->i += 32;
            return 1;
        }
    }
}

void uno_fat_closedir(uno_fat_dir *dh) { free(dh); }
