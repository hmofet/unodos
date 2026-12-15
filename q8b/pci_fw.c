/* q8b/pci_fw.c - pc64_pci.h over the firmware's PCI protocol, Wi-Fi cards only.
 *
 * This board has an M.2 E-key slot for a wireless card and nothing soldered
 * down. pc64's Intel, Realtek and Marvell Wi-Fi drivers work on the card's
 * registers directly; all they need from a platform is configuration space and
 * the address of BAR 0. Both come from EFI_PCI_IO_PROTOCOL here, because there
 * is no port-I/O configuration mechanism on Arm.
 *
 * ONLY network controllers of the "other" kind (class 02/80, which is what
 * Wi-Fi cards report) are ever shown. The other PCI devices on this board are
 * the internal SSD, which UnoDOS must not see, and the Ethernet chip, which the
 * firmware is driving for us (net_snp.c).
 */
#include "q8b.h"
#include "../pc64/pc64_pci.h"
#include <string.h>

/* QEMU has no Wi-Fi card, so test/pci_test.py builds with Q8B_PCI_TEST and lets
 * a wired one through instead: same configuration space, BARs and DMA. */
#ifdef Q8B_PCI_TEST
#define Q8B_PCI_SUBCLASS 0x00
#else
#define Q8B_PCI_SUBCLASS 0x80
#endif

typedef struct PCIIO PCIIO;
typedef EFI_STATUS (*CFG_FN)(PCIIO *, int width, UINT32 off, UINTN n, void *buf);
typedef EFI_STATUS (*MEM_FN)(PCIIO *, int width, UINT8 bar, UINT64 off, UINTN n, void *buf);
struct PCIIO {
    void *PollMem, *PollIo;
    MEM_FN MemRead, MemWrite, IoRead, IoWrite;
    CFG_FN CfgRead, CfgWrite;
    void *CopyMem, *Map, *Unmap, *AllocateBuffer, *FreeBuffer, *Flush;
    EFI_STATUS (*GetLocation)(PCIIO *, UINTN *seg, UINTN *bus, UINTN *dev, UINTN *fn);
    EFI_STATUS (*Attributes)(PCIIO *, int op, UINT64 v, UINT64 *out);
    EFI_STATUS (*GetBarAttributes)(PCIIO *, UINT8 bar, UINT64 *supports, void **res);
};

#define MAXDEV 4
static struct { PCIIO *io; pci_dev d; } g_dev[MAXDEV];
static int g_n = -1;

static void scan(void)
{
    static EFI_GUID gPci = { 0x4CF5B200, 0x68B8, 0x4CA5,
                             { 0x9E, 0xEC, 0xB2, 0x3E, 0x3F, 0x50, 0x02, 0x9A } };
    EFI_BOOT_SERVICES *bs = ((EFI_SYSTEM_TABLE *)uno_pc64_st())->BootServices;
    EFI_HANDLE *h = 0;
    UINTN n = 0, i;
    if (g_n >= 0) return;
    g_n = 0;
    if (bs->LocateHandleBuffer(2, &gPci, 0, &n, &h) != EFI_SUCCESS || !h) return;
    for (i = 0; i < n && g_n < MAXDEV; i++) {
        PCIIO *io = 0;
        UINT32 id = 0, cls = 0;
        UINTN seg = 0, b = 0, d = 0, f = 0;
        if (bs->HandleProtocol(h[i], &gPci, (void **)&io) != EFI_SUCCESS || !io) continue;
        if (io->CfgRead(io, 2, 0, 1, &id) != EFI_SUCCESS || io->CfgRead(io, 2, 8, 1, &cls) != EFI_SUCCESS) continue;
        if ((cls >> 16) != (0x0200u | Q8B_PCI_SUBCLASS)) continue;
        io->GetLocation(io, &seg, &b, &d, &f);
        g_dev[g_n].io = io;
        g_dev[g_n].d.bus = (int)(seg << 8 | b);       /* unique here, and only printed */
        g_dev[g_n].d.dev = (int)d;
        g_dev[g_n].d.fn  = (int)f;
        g_dev[g_n].d.vendor = (unsigned short)id;
        g_dev[g_n].d.device = (unsigned short)(id >> 16);
        q8b_log("pci: card %04x:%04x on bus %x", id & 0xFFFF, id >> 16, g_dev[g_n].d.bus);
        g_n++;
    }
    bs->FreePool(h);
    if (!g_n) q8b_log("pci: no Wi-Fi card in the M.2 E-key slot");
}

static PCIIO *io_of(const pci_dev *d)
{
    int i;
    scan();
    for (i = 0; i < g_n; i++)
        if (g_dev[i].d.bus == d->bus && g_dev[i].d.dev == d->dev && g_dev[i].d.fn == d->fn) return g_dev[i].io;
    return 0;
}

int pci_find_class(unsigned char c, unsigned char s, pci_dev *o)
{
    scan();
    if (c != 0x02 || s != Q8B_PCI_SUBCLASS || !g_n) return 0;
    if (o) *o = g_dev[0].d;
    return 1;
}
int pci_find(unsigned short v, unsigned short dv, pci_dev *o)
{
    int i;
    scan();
    for (i = 0; i < g_n; i++)
        if (g_dev[i].d.vendor == v && g_dev[i].d.device == dv) { if (o) *o = g_dev[i].d; return 1; }
    return 0;
}

unsigned int pci_cfg_read32(const pci_dev *d, int off)
{
    UINT32 v = 0xFFFFFFFFu;
    PCIIO *io = io_of(d);
    if (io) io->CfgRead(io, 2, (UINT32)off & ~3u, 1, &v);
    return v;
}
unsigned short pci_cfg_read16(const pci_dev *d, int off)
{
    unsigned short v = 0xFFFFu;
    PCIIO *io = io_of(d);
    if (io) io->CfgRead(io, 1, (UINT32)off & ~1u, 1, &v);
    return v;
}
void pci_cfg_write32(const pci_dev *d, int off, unsigned int v)
{ PCIIO *io = io_of(d); if (io) io->CfgWrite(io, 2, (UINT32)off & ~3u, 1, &v); }
void pci_cfg_write16(const pci_dev *d, int off, unsigned short v)
{ PCIIO *io = io_of(d); if (io) io->CfgWrite(io, 1, (UINT32)off & ~1u, 1, &v); }

void pci_enable_bus_master(const pci_dev *d)
{
    PCIIO *io = io_of(d);
    /* the firmware's way opens the bridges above the card as well */
    if (io) io->Attributes(io, 2 /* enable */, 0x0200 | 0x0400 /* memory, bus master */, 0);
    pci_cfg_write16(d, 4, (unsigned short)(pci_cfg_read16(d, 4) | 0x6));
}

/* The address the CPU uses for a BAR. It is NOT the number in the BAR: on this
 * SoC the PCI side of the window starts at 1 GB and the CPU side above 16 GB.
 * The firmware describes the window in an ACPI resource record, whose base has
 * been read both ways over the years, so both readings are tried, and the one
 * that shows the same register contents as the firmware's own read wins. */
static int mapped(UINT64 a)
{
    UINT64 p;
    if (!a) return 0;
    __asm__ volatile ("at s1e1w, %1\n\tisb\n\tmrs %0, par_el1" : "=r"(p) : "r"(a));
    return !(p & 1);
}
unsigned long long pci_bar(const pci_dev *d, int n)
{
    PCIIO *io = io_of(d);
    unsigned char *r = 0;
    UINT64 sup = 0, base, off, cand[3];
    UINT32 raw, want = 0, got;
    int i;
    if (!io) return 0;
    raw = pci_cfg_read32(d, 0x10 + 4 * n);
    if (raw & 1) return 0;                             /* an I/O BAR */
    if (io->GetBarAttributes(io, (UINT8)n, &sup, (void **)&r) != EFI_SUCCESS || !r || r[0] != 0x8A) return 0;
    memcpy(&base, r + 14, 8);
    memcpy(&off, r + 30, 8);
    cand[0] = base; cand[1] = base - off; cand[2] = base + off;
    if (io->MemRead(io, 2, (UINT8)n, 0, 1, &want) != EFI_SUCCESS) return 0;
    for (i = 0; i < 3; i++) {
        if (!mapped(cand[i])) continue;
        got = *(volatile UINT32 *)(UINTN)cand[i];
        if (got == want) return cand[i];
    }
    q8b_log("pci: BAR %d is at no address the CPU can reach (%llx %llx)", n, base, off);
    return 0;
}
