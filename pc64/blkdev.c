/* ===========================================================================
 * UnoDOS/pc64 - block-device registry + the firmware-sector fallback backend.
 *
 * The native storage stack (fat.c) sees one flat list of 512 B/s disks.
 * Native controller drivers (ahci.c) register first; then this file wraps any
 * REMAINING firmware EFI Block IO whole-disk handles (skipping disks a native
 * driver already claimed, matched by the controller's PCI device/function in
 * the handle's device path) so NVMe/eMMC/USB disks are still scanned and
 * FAT-mounted by OUR filesystem code - the firmware only moves sectors.
 * ======================================================================== */
#include "uefi.h"
#include "string.h"
#include "blkdev.h"

void *uno_pc64_st(void);             /* uefi_main.c */
int   uno_pc64_detached(void);       /* 1 once ExitBootServices has run (M3) */

#define MAXBLK 12
static uno_bdev g_dev[MAXBLK];
static int      g_ndev;
static int      g_done;

int       uno_blk_count(void)  { return g_ndev; }
uno_bdev *uno_blk_get(int i)   { return (i >= 0 && i < g_ndev) ? &g_dev[i] : 0; }

int uno_blk_register(const uno_bdev *dev)
{
    if (g_ndev >= MAXBLK) return 0;
    g_dev[g_ndev] = *dev;
    g_ndev++;
    return 1;
}

/* ---- EFI Block IO fallback (spec-fixed shapes, same as installer.c) ------- */
typedef struct {
    UINT32 MediaId;
    UINT8  RemovableMedia, MediaPresent, LogicalPartition, ReadOnly, WriteCaching;
    UINT32 BlockSize;
    UINT32 IoAlign;
    UINT64 LastBlock;
} EFI_BLOCK_IO_MEDIA;

typedef struct _EFI_BLOCK_IO EFI_BLOCK_IO;
struct _EFI_BLOCK_IO {
    UINT64 Revision;
    EFI_BLOCK_IO_MEDIA *Media;
    EFI_STATUS (*Reset)(EFI_BLOCK_IO *, EFI_BOOLEAN);
    EFI_STATUS (*ReadBlocks)(EFI_BLOCK_IO *, UINT32, UINT64, UINTN, void *);
    EFI_STATUS (*WriteBlocks)(EFI_BLOCK_IO *, UINT32, UINT64, UINTN, void *);
    EFI_STATUS (*FlushBlocks)(EFI_BLOCK_IO *);
};

typedef struct { UINT8 Type, SubType, Length[2]; } DP_NODE;

static EFI_GUID gBlkGuid = { 0x964e5b21, 0x6459, 0x11d2, { 0x8e,0x39,0x00,0xa0,0xc9,0x69,0x72,0x3b } };
static EFI_GUID gDpGuid  = { 0x09576e91, 0x6d3f, 0x11d2, { 0x8e,0x39,0x00,0xa0,0xc9,0x69,0x72,0x3b } };

/* first PCI node (type 1 / subtype 1) in a device path -> device, function */
static int dp_pci(DP_NODE *dp, int *dev, int *fn)
{
    int guard = 0;
    while (dp && !(dp->Type == 0x7F && dp->SubType == 0xFF)) {
        int l = (int)dp->Length[0] | ((int)dp->Length[1] << 8);
        if (l < 4 || ++guard > 64) return 0;
        if (dp->Type == 1 && dp->SubType == 1 && l >= 6) {
            const unsigned char *b = (const unsigned char *)dp;
            *fn = b[4]; *dev = b[5];
            return 1;
        }
        dp = (DP_NODE *)((unsigned char *)dp + l);
    }
    return 0;
}

static int fw_read(uno_bdev *d, unsigned long long lba, unsigned int n, void *buf)
{
    EFI_BLOCK_IO *b = (EFI_BLOCK_IO *)d->ctx;
    return b->ReadBlocks(b, b->Media->MediaId, lba, (UINTN)n * 512, buf) == EFI_SUCCESS;
}
static int fw_write(uno_bdev *d, unsigned long long lba, unsigned int n, const void *buf)
{
    EFI_BLOCK_IO *b = (EFI_BLOCK_IO *)d->ctx;
    if (b->Media->ReadOnly) return 0;
    return b->WriteBlocks(b, b->Media->MediaId, lba, (UINTN)n * 512, (void *)buf) == EFI_SUCCESS;
}

void *uno_pc64_boot_dp(void);       /* uefi_main.c: boot partition device path */

/* byte length of a device path up to (not including) its END node */
static int dp_bytelen(const unsigned char *dp)
{
    int total = 0, guard = 64;
    while (dp && guard-- > 0 && dp[0] != 0x7F) {
        int l = (int)dp[2] | ((int)dp[3] << 8);
        if (l < 4) return -1;
        total += l; dp += l;
    }
    return total;
}
/* 1 if whole-disk path `pre` is a node-prefix of boot partition path `full` */
static int dp_is_prefix(const unsigned char *pre, const unsigned char *full)
{
    int n = dp_bytelen(pre);
    if (!pre || !full || n <= 0) return 0;
    return memcmp(pre, full, (unsigned long)n) == 0;
}

static void fw_scan(void)
{
    EFI_SYSTEM_TABLE *ST = (EFI_SYSTEM_TABLE *)uno_pc64_st();
    EFI_BOOT_SERVICES *BS;
    EFI_HANDLE *hs = 0; UINTN n = 0, i;
    int fwidx = 0;

    /* GUARD THE USE, not just the pointer. ST->BootServices is a live table
     * only until ExitBootServices; after that the dereference lands in freed
     * memory and faults (#UD at a stale address). The `!ST` test alone does
     * not cover that - ST stays non-NULL forever. This function is only
     * reached from the attached branch of uno_blk_init today, so the check is
     * belt and braces; it is also exactly the shape of the crash that
     * loop-reset an X13 Yoga from its first boot (iwlwifi's
     * arena_init_lowmem, CONFORMANCE-2026-08.md §6), where the same
     * "it can only run while attached" reasoning was written as a comment
     * rather than as a test. acpi_host.c is the pattern: guard every USE. */
    if (!ST || uno_pc64_detached()) return;
    BS = ST->BootServices;
    if (BS->LocateHandleBuffer(2, &gBlkGuid, 0, &n, &hs) != EFI_SUCCESS || !hs)
        return;
    for (i = 0; i < n && g_ndev < MAXBLK; i++) {
        EFI_BLOCK_IO *b = 0; void *dpv = 0;
        int pdev = -1, pfn = -1, k, claimed = 0;
        uno_bdev d;
        if (BS->HandleProtocol(hs[i], &gBlkGuid, (void **)&b) != EFI_SUCCESS || !b)
            continue;
        if (!b->Media || b->Media->LogicalPartition || !b->Media->MediaPresent)
            continue;                          /* whole disks only            */
        if (b->Media->BlockSize != 512)
            continue;                          /* fat.c speaks 512 B sectors  */
        if (BS->HandleProtocol(hs[i], &gDpGuid, &dpv) == EFI_SUCCESS && dpv)
            dp_pci((DP_NODE *)dpv, &pdev, &pfn);
        /* skip disks behind a controller a NATIVE driver already claimed */
        for (k = 0; k < g_ndev; k++)
            if (g_dev[k].native && pdev >= 0 &&
                g_dev[k].pci_dev == pdev && g_dev[k].pci_fn == pfn)
                claimed = 1;
        if (claimed)
            continue;
        memset(&d, 0, sizeof d);
        d.native  = 0;
        d.sectors = b->Media->LastBlock + 1;
        d.name[0]='f'; d.name[1]='w'; d.name[2]=(char)('0'+fwidx); d.name[3]=0;
        d.pci_dev = pdev; d.pci_fn = pfn;
        d.ctx     = b;
        d.read    = fw_read;
        d.write   = fw_write;
        d.dp = dpv;                  /* for authoring a boot entry on this disk */
        /* mark the disk we booted from so the storage safety gate can refuse it */
        { void *bdp = uno_pc64_boot_dp();
          if (dpv && bdp && dp_is_prefix((const unsigned char *)dpv,
                                         (const unsigned char *)bdp)) d.is_boot = 1; }
#ifdef UNO_FW_BOOT_DISK_ONLY
        /* q8b/: the same board holds another system's disks. This port sees
         * only the disk it was started from, so no app and no remote command
         * can reach the others. */
        if (!d.is_boot) continue;
#endif
        if (uno_blk_register(&d)) fwidx++;
    }
    BS->FreePool(hs);
}

void uno_blk_init(void)
{
    if (g_done) return;
    g_done = 1;
    /* ONE driver per controller.  While boot services are live the FIRMWARE
     * owns the AHCI/NVMe controllers, so we must not reprogram their ports
     * (doing so breaks the firmware's own Block IO - it corrupted an installer
     * clone mid-write).  Attached: go through the firmware's Block IO for the
     * sector transport (our FAT code still does all partition + filesystem
     * work).  Detached (post-ExitBootServices, M3): the native drivers are the
     * only ones on the bus, and firmware Block IO is gone. */
    if (uno_pc64_detached()) {
        uno_ahci_init();             /* native controller ownership (no fw)    */
        uno_nvme_init();
        uno_sdhci_init();
        uno_ide_init();              /* last: see the note in uno_blk_detach   */
    } else {
#ifdef UNO_SDHCI_TEST
        /* QEMU-only: take the SDHCI controller eagerly while attached (OVMF
         * ships no SdMmc driver, so nobody else touches it). Registered first
         * so fw_scan's claimed-controller dedup skips any firmware view. */
        uno_sdhci_init();
#endif
        fw_scan();                   /* firmware moves sectors; we own the FS  */
    }
}

/* M3 detach: firmware Block IO just died with ExitBootServices - drop every
 * registered device and re-populate from the native drivers, which are now
 * the only ones on the bus.  Callers then uno_fat_remount(). */
/* unodevices bind pass, weak so the legacy core list (which has blkdev but
 * not uno_devmgr) still links; the strong definition wins the moment the
 * device manager is in the image. */
__attribute__((weak)) int devmgr_bind_all(void) { return 0; }

void uno_blk_detach(void)
{
    g_ndev = 0;
    /* The storage probes decline while the firmware owns their controllers
     * (reprogramming one underneath firmware Block IO once corrupted an
     * installer clone mid-write). We are past ExitBootServices now, so give
     * the registry the pass in which they can finally accept - before the
     * inits below run, so each one finds its device already recorded.
     *
     * Through a weak seam, because unodevices is not in every build's link
     * (the legacy core source list) and blkdev is. */
    devmgr_bind_all();
    uno_ahci_init();
    uno_nvme_init();
    uno_sdhci_init();
    /* LAST, on purpose. A machine with a SATA controller in AHCI mode is
     * served by ahci.c and its ports do not answer at 0x1F0; a machine in
     * compatibility mode has no AHCI to find and lands here. Probing IDE after
     * the modern controllers means a box that somehow presents both registers
     * its disks through the better driver, and the legacy probe finds nothing
     * left to claim. */
    uno_ide_init();
    /* P4: USB mass storage over the (now ours) xHCI - the boot stick, when
     * we booted from USB. No-op when the xHCI stack is compiled out. */
    { int uno_usbmsc_init(void); uno_usbmsc_init(); }
}
