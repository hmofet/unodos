/* q8b/gpu.c - the board's GPU, an Adreno 690, driven directly.
 *
 * UEFI leaves the GPU switched off and has no driver for it. This file powers it,
 * starts its two processors, and gives the rest of the system three things:
 *
 *   q8b_gpu_present()   scales the desktop onto the screen (2D engine)
 *   u3d_backend_adreno  draws uno3d's triangles (3D pipeline)
 *   q8b_gpu_stop()      before a reset
 *
 * How the GPU starts, in order:
 *
 *   clocks, rail    GCC and GPU_CC registers; the "CX" half of the GPU powers up
 *   SMMU            the GPU sees memory only through page tables; we build two
 *   GMU             a small controller inside the GPU that owns the other half's
 *                   power and clock ("GX"). It runs Qualcomm's firmware and takes
 *                   messages through two queues in memory
 *   CP              the command processor. It runs Qualcomm's microcode and reads
 *                   our commands from a ring
 *   zap             the GPU starts in secure mode; TrustZone checks a signed blob
 *                   and only then lets the CP leave it
 *
 * FIRMWARE. Three Qualcomm files, not part of UnoDOS and not in this repository.
 * They are read from \GPU on the boot stick: A660GMU.BIN, A660SQE.FW, GPUZAP.MBN.
 * Without them, or if any step fails, the GPU stays off and the CPU draws, as before.
 *
 * WHERE THE NUMBERS COME FROM. Register names and fields: Mesa's freedreno register
 * database (MIT). Values, tables, the 2D and 3D command streams and both shaders:
 * captured on this board with Mesa's own Vulkan driver (MIT) running. The order of
 * the start sequence was learned from the Linux msm driver; that code is GPL, so
 * none of it is here.
 *
 * Everything is polled, and every wait has a limit.
 */
#include "q8b.h"
#include "gpu.h"
#include "../pc64/pc64_native.h"
#include "../pc64/pc64_fs.h"
#include "../pc64/fat.h"
#include <string.h>

typedef unsigned char u8; typedef unsigned int u32; typedef unsigned long long u64;

#define barrier()  __asm__ volatile ("dsb sy" ::: "memory")
/* The CPU keeps accesses in order only within one device. Here one device switches on
 * the clock or the power of the next, and an access that gets there early stalls the bus
 * for good: only a power cut helps. So each access is finished before the next begins. */
static u32  rd(u64 a)        { u32 v = *(volatile u32 *)(UINTN)a; barrier(); return v; }
static void wr(u64 a, u32 v) { barrier(); *(volatile u32 *)(UINTN)a = v; barrier(); }
#define lo32(x)    ((u32)(u64)(x))
#define hi32(x)    ((u32)((u64)(x) >> 32))
#define PA(p)      ((u64)(UINTN)(p))

#define GCC     0x00100000u
#define GPU     0x03D00000u
#define GPUCC   0x03D90000u
#define SMMU    0x03DA0000u
#define RSCC    0x03DE0000u
#define PDC     0x0B290000u
#define CMDDB   0x80860000u
#define ZAP_MEM 0x8BF00000u                     /* reserved for it in the memory map */
#define ZAP_LEN 0x2000u

/* GPU and GMU registers are numbered in words from the GPU's base */
static u32  g_rd(u32 r)          { return rd(GPU + r * 4); }
static void g_wr(u32 r, u32 v)   { wr(GPU + r * 4, v); }
static void g_wr64(u32 r, u64 v) { g_wr(r, lo32(v)); g_wr(r + 1, hi32(v)); }

static int wait_reg(u32 a, u32 mask, u32 want, int us)
{
    for (; us > 0; us -= 5) {
        if ((rd(a) & mask) == want) return 1;
        uno_native_delay_us(5);
    }
    return (rd(a) & mask) == want;
}
static int wait_gpu(u32 r, u32 mask, u32 want, int us) { return wait_reg(GPU + r * 4, mask, want, us); }

/* ---- is this the right machine? --------------------------------------------------
 * In an emulator none of these addresses exist. Ask the CPU's own page tables before
 * reading, then read ordinary memory the firmware always fills (the power
 * controller's resource list), before touching one register. */
static u64 par(u64 a)
{
    u64 p;
    __asm__ volatile ("at s1e1w, %1\n\tisb\n\tmrs %0, par_el1" : "=r"(p) : "r"(a));
    return p;
}
static int right_machine(void)
{
    static const u32 need[] = { CMDDB, GCC + 0x71000, GCC + 0x52000, GCC + 0x8C000,
        GPU, GPU + 0x3E000, GPU + 0x6D000, GPU + 0x7E000, GPU + 0x8E000, GPUCC, GPUCC + 0x5000, SMMU, SMMU + 0x10000,
        RSCC, PDC + 0x4000, ZAP_MEM };
    u32 i;
    for (i = 0; i < sizeof need / sizeof *need; i++) if (par(need[i]) & 1) return 0;
    return rd(CMDDB + 4) == 0x0C0330DBu;
}

/* ---- memory --------------------------------------------------------------------- */
static EFI_BOOT_SERVICES *bs(void) { return ((EFI_SYSTEM_TABLE *)uno_pc64_st())->BootServices; }

static void clean_inval(const void *p, u64 n)
{
    u64 a = PA(p) & ~63ull, e = PA(p) + n;
    for (; a < e; a += 64) __asm__ volatile ("dc civac, %0" :: "r"(a));
    barrier();
}

/* 2 MB aligned. type 4 = boot services data, as pool memory is */
static void *big_alloc(u32 bytes)
{
    u64 a = 0;
    UINTN n = (bytes + 0x200000u) / 4096;
    if (((EFI_STATUS (*)(int, int, UINTN, u64 *))bs()->AllocatePages)(0, 4, n, &a) != EFI_SUCCESS) return 0;
    return (void *)(UINTN)((a + 0x1FFFFF) & ~0x1FFFFFull);
}

/* Change how the CPU sees memory, through the firmware's own CPU driver. */
enum { MEM_DEVICE = 1, MEM_UNCACHED = 2 };
static int cpu_view(u64 a, u32 bytes, u64 how)
{
    static EFI_GUID id = { 0x26BACCB1, 0x6F42, 0x11D4, { 0xBC, 0xE7, 0x00, 0x80, 0xC7, 0x3C, 0x88, 0x81 } };
    void **cpu = 0;
    if (bs()->LocateProtocol(&id, 0, (void **)&cpu) != EFI_SUCCESS || !cpu) return 0;
    return ((EFI_STATUS (*)(void *, u64, u64, u64))cpu[7])(cpu, a, bytes, how) == EFI_SUCCESS;
}
/* What the GMU, the CP and we all write is kept uncached, so no one sees a stale line. */
static int uncached(void *p, u32 bytes)
{
    clean_inval(p, bytes);
    if (!cpu_view(PA(p), bytes, MEM_UNCACHED)) return 0;
    clean_inval(p, bytes);
    return (par(PA(p)) >> 56) == 0x44;
}

/* The uncached block. Offsets are fixed; see ga() for the GPU's view of it. */
#define M_ICACHE  0x000000u                     /* GMU code, at GMU address 0x4000     */
#define M_ICLEN   0x310000u
#define M_GMUMISC 0x310000u                     /* scratch 16K, log 16K, queues 16K    */
#define M_GMUDBG  0x320000u
#define M_TABLES  0x330000u                     /* page tables, 64 pages               */
#define M_SQE     0x370000u
#define M_RING    0x380000u
#define M_SHARED  0x390000u                     /* fences, read pointer                */
#define M_MDATA   0x3A0000u
#define M_CMD     0x3B0000u                     /* command buffers                     */
#define M_SHADER  0x3C0000u
#define M_VERT    0x400000u                     /* triangles                           */
#define VERT_MAX  0x200000u
#define M_LEN     0x600000u
static u8 *g_m;
static int g_live;                              /* 1 = the GMU runs, 2 = the GX half too */

/* ---- page tables ------------------------------------------------------------------
 * The ordinary Arm format, four levels, 4 KB pages with 2 MB blocks where both
 * addresses allow it. Table 0 is the GPU's, with virtual = physical. Table 1 is the
 * GMU's, whose firmware expects fixed addresses. */
enum { NC = 0, WB = 1,                          /* index into the SMMU's MAIR          */
       PRIV = 16 };                             /* only for the GPU's own processors: they
                                                 * may not run code others could write */
static u64 *g_root[2];
static u32  g_tabs;

static u64 *new_table(void)
{
    u64 *t = (u64 *)(g_m + M_TABLES + 4096 * g_tabs);
    if (g_tabs >= 64) return 0;
    g_tabs++;
    memset(t, 0, 4096);
    return t;
}
static int map(int which, u64 va, u64 pa, u64 len, int attr)
{
    u64 end = va + ((len + 4095) & ~4095ull), leaf = (1ull << 11) | (1ull << 10) | (3ull << 8) | (attr & PRIV ? 0 : 1ull << 6) | ((u64)(attr & 7) << 2);
    while (va < end) {
        u64 *t = g_root[which];
        int lv, big = !((va | pa) & 0x1FFFFF) && end - va >= 0x200000;
        for (lv = 0; lv < (big ? 2 : 3); lv++) {
            u64 *e = &t[(va >> (39 - 9 * lv)) & 511];
            if (!(*e & 1)) { u64 *n = new_table(); if (!n) return 0; *e = PA(n) | 3; }
            if ((*e & 3) != 3) return 0;        /* a block is already there            */
            t = (u64 *)(UINTN)(*e & 0xFFFFFFFFF000ull);
        }
        if (big) { t[(va >> 21) & 511] = pa | leaf | 1; va += 0x200000; pa += 0x200000; }
        else     { t[(va >> 12) & 511] = pa | leaf | 3; va += 4096;     pa += 4096; }
    }
    barrier();
    return 1;
}

/* ---- clocks and the CX rail ------------------------------------------------------- */
static int branch(u32 a)
{
    wr(a, rd(a) | 1);
    return wait_reg(a, 0x80000000u, 0, 1000);
}
static void pll_setup(u32 p, u32 l, u32 alpha)
{
    /* parameters only. The GMU's firmware starts and stops the PLL itself. */
    wr(p + 0x04, l); wr(p + 0x08, 0x44); wr(p + 0x40, alpha);
    wr(p + 0x18, 0x20485699); wr(p + 0x1C, 0x00002261); wr(p + 0x20, 0x2A9A699C);
    wr(p + 0x0C, 0x00000001); wr(p + 0x10, 0x00000805); wr(p + 0x14, 0);
    wr(p + 0x24, 0); wr(p + 0x28, 0); wr(p + 0x2C, 0x01800000);
    wr(p, rd(p) | (1u << 23));
    wr(p, rd(p) & ~1u);
    wr(p + 0x38, 0);
    wr(p, rd(p) | 4);
}
static int rcg(u32 cmd, u32 cfg)
{
    wr(cmd + 4, cfg);
    wr(cmd, rd(cmd) | 1);
    return wait_reg(cmd, 1, 0, 500);
}
static const char *power_on(void)
{
    if ((rd(GCC + 0x71004) & 0x80000001u) != 1) return "its register bus is off";
    if (!(rd(GPUCC + 0x106C) & 1)) return "it is already on, and not by us";        /* starting it twice hangs */
    wr(GCC + 0x52000, rd(GCC + 0x52000) | (3u << 15));         /* 600 and 300 MHz sources */
    wr(GCC + 0x8C014, 1);
    if (!branch(GCC + 0x7115C)) return "the memory clock";
    wr(GCC + 0x71010, rd(GCC + 0x71010) | 1);                  /* these two only run once */
    wr(GCC + 0x71020, rd(GCC + 0x71020) | 1);                  /* something uses them     */
    pll_setup(GPUCC + 0x000, 0x1C, 0xA555);
    pll_setup(GPUCC + 0x100, 0x1A, 0x0AAA);

    wr(GPUCC + 0x106C, 0x00282800);                            /* release the CX rail */
    if (!wait_reg(GPUCC + 0x1540, 0x80000000u, 0x80000000u, 2000)) return "the CX rail";
    uno_native_delay_us(5);                                    /* its memories, after the logic */
    if (!rcg(GPUCC + 0x117C, 0x505) || !rcg(GPUCC + 0x1120, 0x602)) return "clock sources";   /* both 200 MHz */
    wr(GPUCC + 0x11BC, 0); wr(GPUCC + 0x11C0, 0);
    wr(GPUCC + 0x5000, 1);                                     /* a vote; the SMMU's clock */
    wait_reg(GPUCC + 0x5000, 0x80000000u, 0, 1000);
    if (!branch(GPUCC + 0x109C) || !branch(GPUCC + 0x1178) || !branch(GPUCC + 0x1204) ||
        !branch(GPUCC + 0x1098)) return "controller clocks";
    uno_native_delay_us(20);
    return 0;
}

/* ---- SMMU --------------------------------------------------------------------------
 * Streams 0 and 1 are the GPU, 5 the GMU. Anything else faults. */
#define CB(n)  (SMMU + 0x10000 + 0x1000 * (n))
static const char *smmu_on(void)
{
    static const u32 smr[3] = { 0x8C000000, 0x8C000001, 0x8C000005 };
    u32 i, n = rd(SMMU + 0x20) & 0xFF;
    if (n < 3 || n > 128 || ((rd(SMMU + 0x24) >> 0) & 0xFF) < 2) return "the SMMU does not answer";
    wr(SMMU + 0x48, rd(SMMU + 0x48));
    for (i = 0; i < n; i++) { wr(SMMU + 0x800 + 4 * i, 0); wr(SMMU + 0xC00 + 4 * i, 0x20000); }
    for (i = 0; i < 2; i++) {
        wr(CB(i), 0); wr(CB(i) + 0x58, 0xFFFFFFFF);
        wr(SMMU + 0x1800 + 4 * i, 1);                          /* 64-bit page tables  */
        wr(SMMU + 0x1000 + 4 * i, 0x0001F300);                 /* stage 1 only        */
        wr(CB(i) + 0x10, 0x00038071); wr(CB(i) + 0x30, 0x00803510);
        wr(CB(i) + 0x20, lo32(PA(g_root[i]))); wr(CB(i) + 0x24, hi32(PA(g_root[i])) | (i << 16));
        wr(CB(i) + 0x28, 0); wr(CB(i) + 0x2C, 0);
        wr(CB(i) + 0x38, 0xF404FF44); wr(CB(i) + 0x3C, 0xFFFFFFFF);
        wr(CB(i) + 0x04, 0x301);
        wr(CB(i), 0x167);
    }
    for (i = 0; i < 3; i++) { wr(SMMU + 0xC00 + 4 * i, i == 2); wr(SMMU + 0x800 + 4 * i, smr[i]); }
    wr(SMMU + 0x68, 0); wr(SMMU + 0x6C, 0);
    barrier();
    wr(SMMU + 0x70, 0);
    if (!wait_reg(SMMU + 0x74, 1, 0, 2000)) return "the SMMU's flush";
    wr(SMMU, 0x00260406);
    barrier();
    return 0;
}

/* ---- firmware files ----------------------------------------------------------------- */
static u8  *g_fw[3];
static long g_fwlen[3];
static int load_files(void)
{
    static const struct { const char *n; long min, max; } f[3] = {
        { "GPU\\A660GMU.BIN", 0x8000, 0x40000 }, { "GPU\\A660SQE.FW", 0x8000, 0xF000 }, { "GPU\\GPUZAP.MBN", 0x1000, 0x10000 } };
    int v, i, vols = uno_fs_volumes();
    static u8 *buf;
    if (!buf && !(buf = big_alloc(0x80000))) return 0;
    for (v = 1; v < vols; v++) {
        u8 *p = buf;
        for (i = 0; i < 3; i++) {
            long n = uno_fs_size(v, f[i].n);
            if (n < f[i].min || n > f[i].max || uno_fs_read(v, f[i].n, p, n) != n) break;
            g_fw[i] = p; g_fwlen[i] = n; p += (n + 4095) & ~4095l;
        }
        if (i == 3) return 1;
    }
    return 0;
}
static u32 get32(const u8 *p) { u32 v; memcpy(&v, p, 4); return v; }

/* ---- the GMU ------------------------------------------------------------------------- */
#define GMU_LOG  0x60004000u
#define GMU_HFI  0x60008000u
static u8 *gmu_mem(u32 a, u32 n)                /* a GMU address, as ours */
{
    if (a >= 0x4000 && a + n <= M_ICLEN) return g_m + M_ICACHE + a;
    if (a >= 0x60000000u && a + n <= 0x6000C000u) return g_m + M_GMUMISC + (a - 0x60000000u);
    return 0;
}

/* The file is a list of blocks: address, size, type, value, then the data. Blocks
 * with no data only reserve space; all of those are mapped already. */
static const char *gmu_load(void)
{
    const u8 *p = g_fw[0], *e = p + g_fwlen[0];
    while (p + 16 <= e) {
        u32 a = get32(p), n = get32(p + 4), i, reg = 0;
        p += 16;
        if (n & 3 || n > (u32)(e - p)) return "A660GMU.BIN is damaged";
        if (a + n <= 0x4000) reg = 0x1B400 + a / 4;                                     /* its code memory */
        else if (a >= 0x10004000u && a + n <= 0x10008000u) reg = 0x1C400 + (a - 0x10004000u) / 4;      /* and data */
        if (reg) for (i = 0; i < n; i += 4) g_wr(reg + i / 4, get32(p + i));
        else if (n) {
            u8 *d = gmu_mem(a, n);
            if (!d) return "A660GMU.BIN wants memory we did not map";
            memcpy(d, p, n);
        }
        p += n;
    }
    return 0;
}

static const char *gmu_start(void)
{
    static const u32 seq[5] = { 0xEAAAE5A0, 0xE1A1EBAB, 0xA2E0A581, 0xECAC82E2, 0x0020EDAD };
    const char *why;
    u32 i;
    /* the handshake between the GPU's rail and the SoC's power controller */
    wr(RSCC + 0x004 * 4, 1u << 24);
    wr(RSCC + 0x00B * 4, 1);
    for (i = 0; i < 3; i++) { wr(RSCC + (0x00E + 2 * i) * 4, i == 2 ? 0x80000000u : 0); wr(RSCC + (0x00D + 2 * i) * 4, 0); }
    wr(RSCC + 0x100 * 4, 0);
    wr(RSCC + 0x008 * 4, 0x4520); wr(RSCC + 0x009 * 4, 0x4510); wr(RSCC + 0x00A * 4, 0x4514);
    for (i = 0; i < 5; i++) wr(RSCC + (0x180 + i) * 4, seq[i]);
    wr(PDC + 0x1148 * 4, 0); wr(PDC + 0x1140 * 4, 0x80000001u);
    barrier();

    g_wr(0x23B04, 0xFFFFFFFF); g_wr(0x23B06, 0xFFFFFFFF); g_wr(0x1F993, 0xFFFFFFFF);   /* no interrupts */
    g_wr(0x1F8F1, 1); g_wr(0x1F8F0, 1);
    g_wr(0x1F9CC, 1);
    if ((why = gmu_load())) return why;
    g_wr(0x1F81C, 0);                                          /* init result          */
    g_wr(0x1F801, 2);                                          /* boot from its RAM    */
    g_wr(0x1F985, GMU_HFI); g_wr(0x1F984, 1);
    g_wr(0x23B11, 0x802800A0);
    g_wr(0x1F82D, 0x4052);
    g_wr(0x1F982, 0x06090000);                                 /* the chip: A690       */
    g_wr(0x1F900, GMU_LOG | 3);
    for (i = 0; i < 4; i++) g_wr(0x3C03 + i, 0x00071620);
    g_wr(0x1F40F, 1); g_wr(0x1F400, 1); g_wr(0x1F401, 1);
    g_wr(0x1F8C0, 0x09C40400);
    g_wr(0x1F8E8, g_rd(0x1F8E8) | 0xF11);                      /* may ask for rails    */
    g_wr(0x1F800, 1);
    g_wr(0x1F901, 0);
    barrier();
    g_live = 1;
    g_wr(0x1F800, 0);                                          /* run                  */
    if (!wait_gpu(0x1F81C, 0x1FF, 0x100, 100000)) return "its controller does not start";
    g_wr(0x1F986, 1);
    if (!wait_gpu(0x1F980, 1, 1, 20000)) return "its controller opens no queues";
    return 0;
}

/* Messages. Two queues of 1024 words: ours to it, its to us. */
static volatile u32 *g_q;                       /* the queue table                     */
static u32 g_seq;
static void hfi_setup(void)
{
    u32 i;
    g_q = (volatile u32 *)gmu_mem(GMU_HFI, 0x4000);
    memset((void *)(UINTN)g_q, 0, 0x4000);
    g_q[1] = 0x78; g_q[2] = 6; g_q[3] = 12; g_q[4] = 2; g_q[5] = 2;
    for (i = 0; i < 2; i++) {
        volatile u32 *h = g_q + 6 + 12 * i;
        h[0] = 1; h[1] = GMU_HFI + 0x1000 * (i + 1); h[2] = (10u << 8) | i; h[3] = 0x400;
        h[6] = h[7] = h[8] = 1;
    }
    g_seq = 0;
}
static int hfi(u32 id, const u32 *body, u32 words)             /* 1 = it agreed        */
{
    volatile u32 *tx = g_q + 6, *rx = tx + 12, *td = g_q + 0x400, *rr = g_q + 0x800;
    u32 w = tx[11], hdr = (g_seq++ << 20) | ((words + 1) << 8) | id, i;
    u64 end = q8b_ms() + 1000;
    td[w] = hdr; w = (w + 1) & 1023;
    for (i = 0; i < words; i++, w = (w + 1) & 1023) td[w] = body[i];
    for (; w & 3; w = (w + 1) & 1023) td[w] = 0xFAFAFAFA;
    barrier();
    tx[11] = w;
    barrier();
    g_wr(0x1F994, 1);
    while (q8b_ms() < end) {
        u32 r = rx[10], h, n;
        g_wr(0x1F991, g_rd(0x1F992) & 1);
        if (r == rx[11]) { uno_native_delay_us(20); continue; }
        h = rr[r]; n = (h >> 8) & 0xFF;
        if (!n) return 0;
        if ((h >> 16 & 15) == 1 && rr[(r + 1) & 1023] == hdr) {     /* an answer, to this one */
            u32 err = rr[(r + 2) & 1023];
            rx[10] = (r + ((n + 3) & ~3u)) & 1023;
            if (err) q8b_log("gpu: message %x refused: %x", id, err);
            return !err;
        }
        q8b_log("gpu: controller says %x %x %x", h, rr[(r + 1) & 1023], rr[(r + 2) & 1023]);
        rx[10] = (r + ((n + 3) & ~3u)) & 1023;
    }
    return 0;
}

/* The speeds this GPU may run at, and what each needs of the rails. These are the
 * numbers the GMU accepted from Linux on this board. Level 4 is 547 MHz: one step
 * below where the rail has to go up again. */
#define LEVEL 4
static const char *gmu_talk(void)
{
    static const u32 perf[58] = { 9, 3,
        0, ~0u, 0,                  0x00400201, ~0u, 270000,    0x00800202, ~0u, 410000,
        0x00C00303, ~0u, 500000,    0x00E00404, ~0u, 547000,    0x01000505, ~0u, 606000,
        0x01400606, ~0u, 640000,    0x01800707, ~0u, 655000,    0x01A00808, ~0u, 690000,
        [50] = 0, 0, 0x00400202, 200000, 0x00800203, 500000 };
    static const u32 start_fw[1] = { 0 }, vote[3] = { 1, LEVEL, 0 };
    u32 bw[159];
    memset(bw, 0, sizeof bw);
    bw[0] = bw[1] = 1; bw[2] = 3; bw[3] = bw[4] = 1;           /* memory bandwidth: no extra votes */
    bw[5] = 0x5003C; bw[11] = 0x40000000; bw[17] = 0x60000001;
    bw[23] = 0x50004; bw[24] = 0x50000; bw[25] = 0x500AC;
    bw[31] = bw[32] = bw[33] = 0x40000000;
    if (!hfi(0x04, perf, 58)) return "speed table";
    if (!hfi(0x03, bw, 159)) return "bandwidth table";
    if (!hfi(0x0E, start_fw, 1)) return "controller features";
    if (!hfi(0x0A, 0, 0)) return "controller start";
    if (!hfi(0x1E, vote, 3)) return "speed vote";
    /* hold the GX half on */
    g_wr(0x1F994, 1u << 30);
    if (!wait_gpu(0x1F992, 1u << 31, 1u << 31, 20000)) return "the GX rail";
    g_wr(0x1F991, 1u << 31);
    g_live = 2;
    return 0;
}

/* ---- commands --------------------------------------------------------------------- */
static u32 *g_c;                                /* where the next command word goes    */
static u32 odd(u32 v) { v ^= v >> 16; v ^= v >> 8; v ^= v >> 4; return (~0x6996u >> (v & 15)) & 1; }
static void out(u32 v) { *g_c++ = v; }
static void out64(u64 v) { out(lo32(v)); out(hi32(v)); }
static void regs(u32 r, u32 n) { out(0x40000000u | n | (odd(n) << 7) | (r << 8) | (odd(r) << 27)); }
static void op(u32 o, u32 n)   { out(0x70000000u | n | (odd(n) << 15) | (o << 16) | (odd(o) << 23)); }
static void reg(u32 r, u32 v)  { regs(r, 1); out(v); }
enum { CP_WFI = 0x26, CP_BLIT = 0x2C, CP_EVENT = 0x46, CP_IB = 0x3F, CP_ME_INIT = 0x48, CP_SECURE = 0x66,
       CP_LOAD = 0x36, CP_LOAD_GEOM = 0x32, CP_LOAD_FRAG = 0x34, CP_DRAW = 0x38, CP_MARKER = 0x65 };
static void event(u32 e) { op(CP_EVENT, 1); out(e); }

#define RING_WORDS 8192u
static u32 g_wptr, g_fence;
static int g_up;                                /* 1 = running, -1 = failed, off       */
#define SH(n) (((volatile u32 *)(g_m + M_SHARED))[n])
#define SHA(n) (PA(g_m) + M_SHARED + 4 * (n))

static void ring_put(const u32 *w, u32 n)
{
    volatile u32 *r = (volatile u32 *)(g_m + M_RING);
    while (n--) { r[g_wptr] = *w++; g_wptr = (g_wptr + 1) % RING_WORDS; }
}
static void ring_go(void) { barrier(); g_wr(0x807, g_wptr); }

static void gpu_fault(const char *what)
{
    q8b_log("gpu: %s; status %x int %x cp %x hw %x rptr %x/%x ib %x+%x", what, g_rd(0x210), g_rd(0x201), g_rd(0x823),
            g_rd(0x821), g_rd(0x806), g_wptr, g_rd(0x928), g_rd(0x92A));
    q8b_log("gpu: smmu %x at %x%08x, %x; controller %x at %x%08x", rd(CB(0) + 0x58), rd(CB(0) + 0x64), rd(CB(0) + 0x60),
            rd(CB(0) + 0x68), rd(CB(1) + 0x58), rd(CB(1) + 0x64), rd(CB(1) + 0x60));
}
/* Wait for a fence. A dead GPU is switched off for good: the CPU takes over. */
static int wait_fence(u32 f)
{
    u64 t0 = uno_native_rdtsc();
    while ((int)(SH(0) - f) < 0) {
        if (uno_native_rdtsc() - t0 > 500000000ull) { gpu_fault("no answer"); g_up = -1; return 0; }
        __asm__ volatile ("yield");
    }
    return 1;
}
/* run the command buffer built since cmd_begin(); returns its fence */
static u32 g_cmdslot, g_slotfence[4];
static u32 *g_cbase;
static int cmd_begin(void)                      /* 0 = the GPU died                    */
{
    g_cmdslot = (g_cmdslot + 1) & 3;
    g_c = g_cbase = (u32 *)(g_m + M_CMD + 0x4000 * g_cmdslot);
    return !g_slotfence[g_cmdslot] || wait_fence(g_slotfence[g_cmdslot]);
}
static u32 cmd_run(void)
{
    u32 w[16], *save, n = (u32)(g_c - g_cbase);
    save = g_c; g_c = w;
    op(CP_IB, 3); out64(PA(g_cbase)); out(n);
    op(CP_WFI, 0);
    op(CP_EVENT, 4); out(4 /* flush caches, then write */); out64(SHA(0)); out(++g_fence);
    ring_put(w, (u32)(g_c - w));
    g_c = save;
    ring_go();
    return g_slotfence[g_cmdslot] = g_fence;
}

static int cp_idle(void)
{
    int i;
    for (i = 0; i < 100000; i += 5) {
        if (g_rd(0x806) == g_wptr && !(g_rd(0x210) & ~1u)) return 1;
        uno_native_delay_us(5);
    }
    gpu_fault("not idle");
    return 0;
}

/* ---- the crypto engine's way to memory ------------------------------------------------
 * TrustZone checks signatures with the SoC's crypto engine, and it is up to the caller to
 * see that the buses between that and memory are awake.
 *
 * Buses are kept awake by votes sent to the SoC's power controller (RPMh). The processor
 * has a mailbox for them, which the firmware uses too: take it only when it is idle, with
 * interrupts off, and leave it as it was. What to vote for is looked up by name in the
 * controller's own list in memory. */
#define RPMH      0x18220000u                   /* the mailboxes of "driver 2", the OS */
#define BOX       (RPMH + 0xD00 + 1 * 0x2A0)    /* its second one                      */
static u32 rpmh_addr(const char *name)
{
    const u8 *db = (const u8 *)(UINTN)CMDDB, *data = db + 0x90;
    u32 k, i, c;
    for (k = 0; k < 8; k++) {
        u32 h = get32(db + 8 + 16 * k), n = get32(db + 8 + 16 * k + 4) >> 16;      /* {id, entries}, {data, count} */
        if (!(h & 0xFFFF)) break;
        for (i = 0; i < n && i < 512; i++) {
            const u8 *e = data + (h >> 16) + 24 * i;
            for (c = 0; c < 8 && e[c] == (u8)name[c]; c++) if (!name[c]) break;
            if (c == 8 || (!name[c] && !e[c])) return get32(e + 16);
        }
    }
    return 0;
}
static int rpmh_vote(const u32 (*cmd)[2], u32 n)
{
    u32 v3 = (rd(RPMH) >> 16 & 0xFF) == 3, step = v3 ? 24 : 20, at = v3 ? 0x34 : 0x30, i;
    u32 cmpl = BOX + (v3 ? 0x20 : 0x10), ctl = BOX + (v3 ? 0x24 : 0x14), idle = BOX + (v3 ? 0x28 : 0x18), en = BOX + (v3 ? 0x2C : 0x1C);
    u32 was_en = 0, was_cmpl = 0, was_ctl = 0;
    UINTN tpl = ((UINTN (*)(UINTN))bs()->RaiseTPL)(31);
    int ok = wait_reg(idle, 1, 1, 10000);
    if (ok) {
        was_en = rd(en); was_cmpl = rd(cmpl); was_ctl = rd(ctl);
        wr(RPMH + 0xD00 + 8, 2);
        for (i = 0; i < n; i++) {
            wr(BOX + at + step * i, 0x10108);                  /* a write, and answer it */
            wr(BOX + at + step * i + 4, cmd[i][0]); wr(BOX + at + step * i + 8, cmd[i][1]);
        }
        wr(cmpl, (1u << n) - 1); wr(en, (1u << n) - 1);
        wr(ctl, rd(ctl) & ~(1u << 24)); wr(ctl, rd(ctl) & ~(1u << 16));
        wr(ctl, 1u << 16); wr(ctl, 1u << 16 | 1u << 24);       /* send */
        for (i = 0; i < n; i++) ok &= wait_reg(BOX + at + step * i + 12, 1u << 16, 1u << 16, 10000);
        wr(ctl, rd(ctl) & ~(1u << 24)); wr(ctl, was_ctl & ~(1u << 24));
        wr(en, was_en); wr(cmpl, was_cmpl);
        wr(RPMH + 0xD00 + 8, 2);                               /* the firmware need not hear of it */
    }
    ((void (*)(UINTN))bs()->RestoreTPL)(tpl);
    return ok;
}
static int crypto_awake(void)
{
    u32 cmd[2][2] = { { rpmh_addr("SN4"), 0x6FFFFFFF }, { rpmh_addr("CE0"), 0x6FFFFFFF } };        /* commit, all you have */
    return !(par(RPMH) & 1) && cmd[0][0] && cmd[1][0] && rpmh_vote((const u32 (*)[2])cmd, 2);
}

/* ---- leaving secure mode ----------------------------------------------------------- */
/* A call into TrustZone. These are "yielding" calls: an interrupt of ours may come in
 * between, TrustZone then returns 1, and it must be told to go on (x0 = 1, and the x6 it
 * gave us). Making the same call again instead leaves both sides waiting for good. A
 * timer tick lands in a call by chance, so that mistake hangs only some of the boots. */
#define SMC_AGAIN  1ull
#define SMC_BUSY   ((u64)-12)
static u64 smc(u32 fn, u64 args, u64 a, u64 b, u64 c, u64 *res)
{
    register u64 x0 __asm__("x0"), x1 __asm__("x1"), x2 __asm__("x2"), x3 __asm__("x3"), x4 __asm__("x4"),
                 x5 __asm__("x5"), x6 __asm__("x6");
    u64 r0, r1, r6, start;
    int tries;
    for (tries = 0; tries < 20; tries++) {
        start = 0x42000000u | fn; r6 = 0;
        do {
            x0 = start; x1 = args; x2 = a; x3 = b; x4 = c; x5 = 0; x6 = r6;
            __asm__ volatile ("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6)
                :: "x7","x8","x9","x10","x11","x12","x13","x14","x15","x16","x17","memory");
            r0 = x0; r1 = x1; r6 = x6;
            start = SMC_AGAIN;
        } while (r0 == SMC_AGAIN);
        if (r0 != SMC_BUSY) break;
        uno_native_delay_us(30000);
    }
    if (res) *res = r1;
    return r0;
}
static const char *zap(void)
{
    const u8 *f = g_fw[2], *p = f + get32(f + 28);
    u32 n = (u32)(f[44] | f[45] << 8), i, hash = 0, hoff = 0, pa = 0, off = 0, len = 0, mem = 0, ehdr = get32(p + 16);
    u64 r = 0, e;
    if (get32(f) != 0x464C457Fu || f[4] != 1 || n > 8) return "GPUZAP.MBN is not what we expect";
    for (i = 0; i < n; i++, p += 32) {
        u32 fl = get32(p + 24);
        if ((fl >> 24 & 7) == 2) { hoff = get32(p + 4); hash = get32(p + 16); }
        else if (get32(p) == 1) { pa = get32(p + 12); off = get32(p + 4); len = get32(p + 16); mem = get32(p + 20); }
    }
    if (!hash || !len || mem > ZAP_LEN || len > mem || (long)(hoff + hash) > g_fwlen[2] || (long)(off + len) > g_fwlen[2] ||
        ehdr + hash > 0x10000) return "GPUZAP.MBN is not what we expect";
    (void)pa;                                   /* one segment, so it goes at the start */
    if (!crypto_awake()) return "the crypto engine's way to memory";
    memcpy(g_m + M_MDATA, f, ehdr);
    memcpy(g_m + M_MDATA + ehdr, f + hoff, hash);
    barrier();
    if ((e = smc(0x201, 0x82, 13, PA(g_m) + M_MDATA, 0, &r)) || r) { q8b_log("gpu: zap init %llx %llx", e, r); return "TrustZone, step 1"; }
    if ((e = smc(0x202, 3, 13, ZAP_MEM, (mem + 4095) & ~4095u, &r)) || r) { q8b_log("gpu: zap mem %llx %llx", e, r); return "TrustZone, step 2"; }
    /* TrustZone is about to lock this memory. Ordinary memory may be read by the CPU at
     * any time, on a guess, and such a read would now be a violation. Device memory not. */
    if (!cpu_view(ZAP_MEM, ZAP_LEN, MEM_DEVICE) || (par(ZAP_MEM) >> 56 & 0xF0)) return "the memory for TrustZone";
    for (i = 0; i < ZAP_LEN; i += 4) wr(ZAP_MEM + i, i < len ? get32(f + off + i) : 0);
    if ((e = smc(0x205, 1, 13, 0, 0, &r)) || r) { q8b_log("gpu: zap auth %llx %llx", e, r); return "TrustZone, step 3"; }
    return 0;
}

static const char *cp_start(void)
{
    static const u32 set[][2] = {
        { 0xF803, 0 }, { 0xF800, 0 }, { 0xF801, 0 }, { 0xF802, 0 },
        /* 64-bit addresses, block by block */
        { 0x842, 1 }, { 0xC01, 1 }, { 0x8601, 1 }, { 0x8E05, 1 }, { 0x9E01, 1 }, { 0xBE05, 1 },
        { 0xA601, 1 }, { 0x9601, 1 }, { 0xE00, 1 }, { 0xAE01, 1 }, { 0xB601, 1 }, { 0xF810, 1 },
        { 0x50B, 0xFFFFFFFF },
        { 0xE05, 0xFFFFFFC0 }, { 0xE06, 0x1FFFF }, { 0xE09, 0xFFFFF000 }, { 0xE0A, 0x1FFFF }, { 0xE07, 0xFFFFF000 }, { 0xE08, 0x1FFFF },
        { 0xE18, 0x804 }, { 0xE17, 4 },
        { 0x8C2, 0x02000140 }, { 0x8C1, 0x8040362C }, { 0xB34, 0x20 }, { 0x8C3, 128 },
        { 0x9E00, 0x00800200 }, { 0x98D, 1 }, { 0x500, 1 },
        { 0x8E08, 0x816 }, { 0xB604, 6 }, { 0xAE02, 0x26 }, { 0xE01, 0x600000 },     /* memory layout of this SoC */
        { 0x1F, 0x404FFFFF }, { 0xE19, 0x81 },
        { 0xB608, 0 }, { 0xB609, 0x3FE05FF4 }, { 0xB60A, 0x3FA0EBEE }, { 0xB60B, 0x3F5193ED }, { 0xB60C, 0x3F0243F0 },
        { 0x841, 0x28801 }, { 0x11, 0 }, { 0xE3C, 0x90 }, { 0x844, 0x6E }, { 0x38, 0 } };
    const char *why;
    u32 w[16], i;
    g_wr(0x3C45, 0); (void)g_rd(0x3C45); g_wr(0x16, 0); (void)g_rd(0x16);             /* let it use the bus */
    for (i = 0; i < sizeof set / sizeof *set; i++) g_wr(set[i][0], set[i][1]);
    memcpy(g_m + M_SQE, g_fw[1] + 4, (size_t)g_fwlen[1] - 4);
    memset(g_m + M_SHARED, 0, 4096);
    g_wptr = 0; g_fence = 0;
    barrier();
    g_wr64(0x830, PA(g_m) + M_SQE);
    g_wr64(0x800, PA(g_m) + M_RING);
    g_wr(0x802, 0x20C);                                        /* 32 KB */
    g_wr64(0x804, SHA(16));
    g_wr(0x808, 1);

    g_c = w;
    op(CP_ME_INIT, 8); out(0x2F); out(3); out(0x20000000); for (i = 0; i < 5; i++) out(0);
    ring_put(w, (u32)(g_c - w)); ring_go();
    if (!cp_idle()) return "its command processor does not start";
    if ((why = zap())) return why;
    g_c = w; op(CP_SECURE, 1); out(0);
    ring_put(w, (u32)(g_c - w)); ring_go();
    if (!cp_idle()) return "it stays in secure mode";
    return 0;
}

/* ---- drawing: what both engines need ------------------------------------------------ */
static void common_state(void)
{
    static const u32 s[][2] = {
        { 0xAAF2, 0x00C00000 }, { 0x9804, 0x1F }, { 0x9805, 7 }, { 0xA0F8, 7 }, { 0xB600, 0x04C00000 }, { 0x8600, 0 },
        { 0xAE03, 0x1400 }, { 0xAE00, 0x01200000 }, { 0x0E19, 0x84 }, { 0xBE04, 0 }, { 0x9600, 0x02000400 }, { 0x0E12, 1 },
        { 0xAE04, 0 }, { 0xAE0F, 0x3F }, { 0xB605, 0x44 }, { 0xBE00, 0x80 }, { 0xBE01, 0 }, { 0xAB20, 0 }, { 0xB182, 0 },
        { 0xBB11, 0 }, { 0xA9A8, 0 }, { 0xAB00, 5 }, { 0xA009, 3 }, { 0x8811, 0x10 }, { 0x8110, 0 },
        { 0x8818, 0 }, { 0x8819, 0 }, { 0x881A, 0 }, { 0x881B, 0 }, { 0x881C, 0 }, { 0x881D, 0 }, { 0x881E, 0 }, { 0x88F0, 0 },
        { 0x9236, 0 }, { 0x9300, 0 }, { 0x9306, 1 }, { 0xB183, 0 }, { 0x80AF, 0 }, { 0x8099, 0 }, { 0x980A, 0 },
        { 0x9210, 0 }, { 0x9211, 0 }, { 0x9602, 0 }, { 0x9E72, 0 }, { 0xB309, 0xA2 }, { 0xB986, 0xFC }, { 0xA007, 0 },
        { 0x8864, 0 }, { 0x8E04, 0x00100000 }, { 0x8E01, 0 }, { 0xB800, 0x102 },
        { 0x8E07, 0x40000000 } };                              /* draw to memory, not to the GPU's tile RAM */
    u32 i;
    event(0x31);                                               /* drop stale cache lines */
    reg(0xBB08, 0xFFFFF);
    op(CP_WFI, 0);
    for (i = 0; i < sizeof s / sizeof *s; i++) reg(s[i][0], s[i][1]);
}
static void flush_color(void) { op(CP_EVENT, 4); out(0x1D); out64(SHA(8)); out(0); }
static void flush_depth(void) { op(CP_EVENT, 4); out(0x1C); out64(SHA(8)); out(0); }

#define XY(x, y)  ((u32)(x) | ((u32)(y) << 16))
enum { F_RGBA = 0x30, F_BGRA = 0x430, F_Z32_TILED = 0x34A };
static void blit_dst(u32 fmt, u64 base, u32 pitch, int x0, int y0, int x1, int y1)
{
    regs(0x8405, 2); out(XY(x0, y0)); out(XY(x1, y1));
    regs(0x8C17, 4); out(fmt); out64(base); out(pitch / 64);
    regs(0x8C20, 3); out64(base); out(0);
}
/* Scale a rectangle of a w x h picture. Corners are inclusive, pixels are repeated. */
static void blit(u64 src, u32 sfmt, u32 spitch, int w, int h, int sx0, int sy0, int sx1, int sy1,
                 u64 dst, u32 dfmt, u32 dpitch, int x0, int y0, int x1, int y1)
{
    reg(0x8C01, 0); reg(0x8C00, 0x00F03000); reg(0x8400, 0x00F03000); reg(0xACC0, 0xF180);
    regs(0x8401, 4); out((u32)sx0 << 8); out((u32)sx1 << 8); out((u32)sy0 << 8); out((u32)sy1 << 8);
    regs(0xB4C0, 5); out(0x00500000 | sfmt); out((u32)w | ((u32)h << 15)); out64(src); out((spitch / 64) << 9);
    regs(0xB4CA, 3); out64(src); out(0);
    blit_dst(dfmt, dst, dpitch, x0, y0, x1, y1);
    op(CP_BLIT, 1); out(3);
}
static void fill(u32 cntl, u32 info, const u32 c[4], u32 fmt, u64 dst, u32 pitch, int w, int h)
{
    reg(0x8C01, 0); reg(0x8C00, cntl); reg(0x8400, cntl); reg(0xACC0, info);
    regs(0x8401, 4); out(0); out((u32)(w - 1) << 8); out(0); out((u32)(h - 1) << 8);
    regs(0x8C2C, 4); out(c[0]); out(c[1]); out(c[2]); out(c[3]);
    blit_dst(fmt, dst, pitch, 0, 0, w - 1, h - 1);
    op(CP_BLIT, 1); out(3);
}

/* ---- the pictures --------------------------------------------------------------------
 * One cached block: the desktop as the CPU drew it, the 3D picture, its depth buffer.
 * The GPU reads and writes it through the CPU's caches (it is a coherent master on
 * this SoC), so nothing needs flushing. */
#define P_MAX    (1920u * 1088u * 4u)
static u8 *g_pic;                               /* 3 x P_MAX                           */
#define P_DESK   (PA(g_pic))
#define P_COLOR  (PA(g_pic) + P_MAX)
#define P_DEPTH  (PA(g_pic) + 2 * P_MAX)

/* Is it really coherent, and does it draw what it is told? Fill a small picture with
 * the GPU over memory the CPU has in its cache, scale it, and look at the result. */
static const char *self_test(void)
{
    static const u32 c[4] = { 0x11, 0x22, 0x33, 0xFF };
    volatile u32 *s = (volatile u32 *)g_pic, *d = (volatile u32 *)(UINTN)P_COLOR;
    int i, x, y;
    for (i = 0; i < 64 * 128; i++) d[i] = 0xDEADBEEF;
    for (i = 0; i < 64 * 64; i++) s[i] = 0;
    cmd_begin(); common_state();
    fill(0x00F03080, 0xF180, c, F_RGBA, P_DESK, 256, 64, 32);
    flush_color();
    if (!wait_fence(cmd_run())) return "the first drawing";
    if (s[0] != 0xFF332211u || s[64 * 31 + 63] != 0xFF332211u || s[64 * 32]) { q8b_log("gpu: fill gave %x %x %x", s[0], s[64 * 31 + 63], s[64 * 32]); return "the fill test"; }
    for (y = 0; y < 32; y++) for (x = 0; x < 32; x++) s[y * 64 + x] = 0xFF000000u | (u32)(x * 7 + y * 0x500) | 0x80000;
    cmd_begin(); common_state();
    blit(P_DESK, F_RGBA, 256, 64, 32, 4, 2, 27, 29, P_COLOR, F_BGRA, 256, 8, 4, 55, 59);
    flush_color();
    if (!wait_fence(cmd_run())) return "the first copy";
    for (y = 4; y < 60; y++) for (x = 8; x < 56; x++) {
        u32 p = s[(y / 2) * 64 + x / 2], q = 0xFF000000u | (p & 0xFF) << 16 | (p & 0xFF00) | (p >> 16 & 0xFF);
        if (d[y * 64 + x] != q) { q8b_log("gpu: copy at %d,%d gave %x, not %x", x, y, d[y * 64 + x], q); return "the copy test"; }
    }
    if (d[0] != 0xDEADBEEF || d[4 * 64 + 7] != 0xDEADBEEF || d[4 * 64 + 56] != 0xDEADBEEF || d[60 * 64 + 8] != 0xDEADBEEF) return "the copy test's edges";
    return 0;
}

static u64 g_scan, g_mapped, g_maplen; static u32 g_scanpitch; static int g_scanw, g_scanh, g_scanfmt;
static int find_screen(void)          /* 1 = a screen the 2D engine can write to */
{
    static EFI_GUID id = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
    EFI_GRAPHICS_OUTPUT_PROTOCOL *g = 0;
    if (bs()->LocateProtocol(&id, 0, (void **)&g) != EFI_SUCCESS || !g || !g->Mode->FrameBufferBase) return 0;
    g_scan = (u64)g->Mode->FrameBufferBase; g_scanpitch = g->Mode->Info->PixelsPerScanLine * 4;
    g_scanw = (int)g->Mode->Info->HorizontalResolution; g_scanh = (int)g->Mode->Info->VerticalResolution;
    g_scanfmt = g->Mode->Info->PixelFormat == 1 ? F_BGRA : g->Mode->Info->PixelFormat == 0 ? F_RGBA : 0;
    if (!g_scanfmt || g_scanpitch % 64 || g_scan % 64) return 0;
    if (!g_mapped) { g_mapped = g_scan; g_maplen = (u64)g_scanpitch * g_scanh; }     /* bring_up maps this */
    return g_scan == g_mapped && (u64)g_scanpitch * g_scanh <= g_maplen;
}

static const char *bring_up(void)
{
    const char *why;
    u8 *misc;
    if (!g_m && !(g_m = big_alloc(M_LEN))) return "no memory";
    if (!g_pic && !(g_pic = big_alloc(3 * P_MAX))) return "no memory";
    if (!uncached(g_m, M_LEN)) return "no uncached memory";
    memset(g_m, 0, M_VERT);
    (void)find_screen();                        /* without one, 3D still works         */
    g_tabs = 0;
    g_root[0] = new_table(); g_root[1] = new_table();
    misc = g_m + M_GMUMISC;
    if (!map(0, PA(g_m) + M_SQE, PA(g_m) + M_SQE, 0x10000, NC | PRIV) ||
        !map(0, PA(g_m) + M_RING, PA(g_m) + M_RING, M_LEN - M_RING, NC) || !map(0, PA(g_pic), PA(g_pic), 3 * P_MAX, WB) ||
        (g_mapped && !map(0, g_mapped, g_mapped, g_maplen, NC)) ||
        !map(1, 0x4000, PA(g_m) + 0x4000, M_ICLEN - 0x4000, NC | PRIV) || !map(1, 0x60000000, PA(misc), 0xC000, NC | PRIV) ||
        !map(1, 0x60400000, PA(g_m) + M_GMUDBG, 0x7000, NC | PRIV)) return "page tables";
    if ((why = power_on())) return why;
    if ((why = smmu_on())) return why;
    hfi_setup();
    if ((why = gmu_start()) || (why = gmu_talk())) { gpu_fault(why); return why; }
    if ((why = cp_start())) return why;
    return 0;
}

/* A GPU started wrongly can stall the CPU's own bus access, and then not even the
 * firmware's watchdog gets the board back. It usually has no screen or keyboard, and
 * after a power cut it boots whatever it booted last. So a start that never finished
 * must not be tried again: a note on the stick says one is under way. */
#define NOTE "GPU\\STATE.TXT"
static const char k_begin[] = "starting. If it still says so later, the start hung the board, and the GPU\r\n"
                              "stays off until this file is deleted.\r\n";
static const char k_end[]   = "finished.                                                                 \r\n"
                              "                                     \r\n";
_Static_assert(sizeof k_begin == sizeof k_end, "the one must cover the other");
static int note(int v, const char *t)
{
    int ok = uno_fs_write(v, NOTE, (const u8 *)t, sizeof k_begin - 1) > 0;
    uno_fat_sync();
    return ok;
}
static int note_vol(void)
{
    int v, n = uno_fs_volumes();
    for (v = 1; v < n; v++) if (uno_fs_size(v, "GPU\\A660GMU.BIN") > 0) return v;
    return -1;
}

int q8b_gpu_start(void)
{
    const char *why;
    u8 was[256];
    int v;
    u64 t0;
    if (g_up) return g_up > 0;
    g_up = -1;
    if (!right_machine()) return 0;
    if (!load_files()) { q8b_log("gpu: no firmware in \\GPU on the stick; the CPU draws"); return 0; }
    v = note_vol();
    if (uno_fs_read(v, NOTE, was, sizeof was) > 0 && was[0] == 's') { q8b_log("gpu: off: its last start hung the board (\\" NOTE ")"); return 0; }
    if (!note(v, k_begin)) { q8b_log("gpu: off: the stick is read only"); return 0; }
    t0 = q8b_ms();
    if (!(why = bring_up())) { g_up = 1; why = self_test(); }
    if (why) { q8b_log("gpu: off, the CPU draws: %s", why); q8b_gpu_stop(); }
    else q8b_log("gpu: Adreno 690 up in %d ms", (int)(q8b_ms() - t0));
    note(v, k_end);
    return g_up > 0;
}
int q8b_gpu_up(void) { return g_up > 0; }

/* ---- the desktop ----------------------------------------------------------------------
 * uefi_main.c has the new picture and knows which rows changed, and where. Copy just
 * that into P_DESK and let the GPU scale it onto the screen. A whole-number scale is done
 * rectangle by rectangle; any other redraws everything, so that no seam can show. */
#define MAX_RECTS 48
int q8b_gpu_present(const unsigned *px, int w, int h, const unsigned char *dirty, const short *x0, const short *x1,
                    int ox, int oy, int ow, int oh, int swap)
{
    static u32 last;
    static int lw, lh, low, loh;
    u32 pitch = ((u32)w * 4 + 63) & ~63u;
    int y, n = 0, whole, k = w > 0 ? ow / w : 0;
    struct { int x0, y0, x1, y1; } r[MAX_RECTS];
    if (g_up <= 0 || !find_screen()) return 0;
    if (ox < 0 || oy < 0 || ox + ow > g_scanw || oy + oh > g_scanh || pitch * (u32)h > P_MAX) return 0;
    if (!!swap != (g_scanfmt == F_BGRA)) return 0;
    if (!wait_fence(last)) return -1;           /* the GPU may still be reading the last one */
    whole = k < 1 || ow != w * k || oh != h * k;
    if (lw != w || lh != h || low != ow || loh != oh) whole = 1;
    lw = w; lh = h; low = ow; loh = oh;
    for (y = 0; y < h; y++) {
        int a = x0[y], b = x1[y];
        if (!dirty[y]) continue;
        memcpy(g_pic + pitch * (u32)y + 4 * a, px + (long)w * y + a, (size_t)(b - a + 1) * 4);
        if (n && (r[n - 1].y1 == y - 1 || n == MAX_RECTS)) {
            if (a < r[n - 1].x0) r[n - 1].x0 = a;
            if (b > r[n - 1].x1) r[n - 1].x1 = b;
            r[n - 1].y1 = y;
        } else { r[n].x0 = a; r[n].x1 = b; r[n].y0 = r[n].y1 = y; n++; }
    }
    if (!n) return 1;
    if (whole) { r[0].x0 = r[0].y0 = 0; r[0].x1 = w - 1; r[0].y1 = h - 1; n = 1; }
    if (!cmd_begin()) return -1;
    common_state();
    for (y = 0; y < n; y++)
        if (whole) blit(P_DESK, F_RGBA, pitch, w, h, 0, 0, w - 1, h - 1, g_scan, g_scanfmt, g_scanpitch, ox, oy, ox + ow - 1, oy + oh - 1);
        else blit(P_DESK, F_RGBA, pitch, w, h, r[y].x0, r[y].y0, r[y].x1, r[y].y1, g_scan, g_scanfmt, g_scanpitch,
                  ox + r[y].x0 * k, oy + r[y].y0 * k, ox + (r[y].x1 + 1) * k - 1, oy + (r[y].y1 + 1) * k - 1);
    flush_color();
    last = cmd_run();
    return 1;
}

/* ---- triangles --------------------------------------------------------------------------
 * uno3d hands over triangles in screen coordinates: x, y, depth 0..1, colour 0..255, all
 * floats. They go to the GPU as they are. The vertex shader moves x and y to the GPU's
 * -1..1 range and the colour to 0..1; the pixel shader passes the colour through.
 * Both were written in GLSL and compiled by Mesa for this GPU. */
static const u32 k_vs[8] = {
    0x3F800000, 0x204CC003,                     /* mov   r0.w, 1.0                     */
    0x37E297E0, 0x63800900,                     /* mad   r0.xy = r0.xy * c504.xy + c504.zw */
    0x10040004, 0x40700A07,                     /* mul   r1.w,r2.xy = r1.xyz * c1.x    */
    0x00000000, 0x03000000 };                   /* end                                 */
static const u32 k_ps[6] = {
    0x00002000, 0x47308A02,                     /* bary  r0.zw,r1.x = the colour here  */
    0x3F800000, 0x204CC005,                     /* mov   r1.y, 1.0                     */
    0x00000000, 0x03000000 };                   /* end                                 */
#define VS_AT (PA(g_m) + M_SHADER)
#define PS_AT (PA(g_m) + M_SHADER + 0x100)

static float *g_vp;                             /* where the next triangle goes        */
static int g_3w, g_3h, g_3n;
static u32 g_3clear;

static u32 fbits(float f) { u32 v; memcpy(&v, &f, 4); return v; }
static void table(const u32 (*t)[2], u32 n) { u32 i; for (i = 0; i < n; i++) reg(t[i][0], t[i][1]); }
#define TABLE(t) table(t, sizeof t / sizeof *t)

/* How far outside the picture a triangle may reach before it has to be cut: 32767
 * pixels, written as a 3.6 bit float in units of half the picture. */
static u32 guard(int size)
{
    float half = (float)size / 2, g = (32767.0f - half) / half;
    int e = 0;
    while (g >= 1.0f) { g /= 2; e++; }
    return e < 1 || e > 8 ? 0x1FF : ((u32)(e - 1) << 6) | ((u32)(g * 128.0f) - 64);
}

int q8b_gpu_3d_begin(int w, int h, unsigned rgb)               /* 0xBBGGRR             */
{
    if (g_up <= 0 || w < 1 || h < 1 || (u32)((w + 63) & ~63) * (u32)((h + 15) & ~15) * 4u > P_MAX) return 0;
    g_3w = w; g_3h = h; g_3clear = rgb; g_3n = 0;
    g_vp = (float *)(g_m + M_VERT);
    return 1;
}
void q8b_gpu_3d_tri(const float *v18)
{
    if ((g_3n + 1) * 72 > (int)VERT_MAX) return;
    memcpy(g_vp, v18, 72);
    g_vp += 18; g_3n++;
}

static void draw_state(u32 pitch, u32 lines)
{
    static const u32 fixed[][2] = {
        { 0x8100, 0 }, { 0x8103, 0 }, { 0x8104, 0 }, { 0x8105, 0 }, { 0x8106, 0 }, { 0x8107, 0 },   /* no coarse depth */
        { 0x8890, 0 }, { 0x88D4, 0 }, { 0xB4D1, 0 }, { 0xB307, 0 },
        { 0x80A1, 0x03C00000 }, { 0x8800, 0x03C00000 }, { 0x88D3, 0 },                              /* draw to memory  */
        { 0x8098, 4 }, { 0x8881, 0 },
        { 0x8102, 0x30 }, { 0x880E, 0 }, { 0x880F, 0 }, { 0xA98A, 0 }, { 0x8004, 0 }, { 0x8801, 0x10 },
        { 0x9B00, 0 }, { 0x9802, 0 },
        { 0xB300, 0 }, { 0xB301, 4 }, { 0x80A2, 0 }, { 0x80A3, 4 }, { 0x8802, 0 }, { 0x8803, 4 },   /* one sample      */
        /* shader stages: a vertex and a pixel shader, shared constants */
        { 0xBB11, 1 }, { 0xAB00, 0xD }, { 0xBB08, 0x19F }, { 0xB800, 0x102 }, { 0xB801, 0 }, { 0xB802, 0 }, { 0xB803, 0 },
        { 0xBB10, 0x100 }, { 0xA823, 0x100 }, { 0xA83B, 0 }, { 0xA863, 0 }, { 0xA894, 0 }, { 0xAB04, 0x100 } };
    static const u32 vs[][2] = {
        { 0xA81E, 0 }, { 0xA81F, 0 }, { 0xA820, 0 }, { 0xA821, 0 }, { 0xA825, 0 }, { 0x9B07, 6 }, { 0xA008, 6 },
        { 0xA000, 0x202 }, { 0xA0D0, 0x07 }, { 0xA0D1, 0x47 },                 /* inputs: r0.xyz, r1.xyz             */
        { 0xA001, 0xFCFCFCFC }, { 0xA002, 0xFCFC }, { 0xA003, 0xFCFCFCFC }, { 0xA004, 0xFC }, { 0xA005, 0xFCFC },
        { 0x9216, 0 }, { 0x9305, 0 }, { 0x9808, 0 }, { 0x9200, 0 }, { 0x9208, 0 },
        { 0xA803, 0x0F000707 }, { 0xA813, 0x300 }, { 0x9301, 0x00FF0307 },     /* outputs: colour, position          */
        { 0x9101, 0x00FFFF00 }, { 0x9311, 0x00FFFF00 }, { 0x8001, 0 }, { 0x9B01, 7 }, { 0xA802, 2 },
        { 0x9104, 0x00FFFFFF }, { 0x9314, 0x00FFFFFF }, { 0x809B, 0 } };
    static const u32 ps[][2] = {
        { 0xA985, 0 }, { 0xA986, 0 }, { 0xA987, 0 }, { 0xA988, 0 }, { 0xA9A9, 0 }, { 0xA006, 0 }, { 0x9806, 0 },
        { 0xA99E, 0 }, { 0xB982, 7 }, { 0xB983, 0xFCFCFCFC }, { 0xB984, 0xFCFCFC00 }, { 0xB985, 0xFCFCFCFC },
        { 0xB986, 0xFCFC }, { 0xB980, 3 }, { 0x8005, 1 }, { 0x8809, 0x401 }, { 0x880A, 0 }, { 0x8810, 0 },
        { 0x8101, 0 }, { 0x8109, 0 }, { 0x9212, 0xFFFFFFF8 }, { 0x9213, ~0u }, { 0x9214, ~0u }, { 0x9215, ~0u },
        { 0x9304, 0xFF01FF03 }, { 0xA98C, 0xFCFCFC00 }, { 0xA98E, 2 }, { 0xA98B, 0xF }, { 0x880B, 0 }, { 0x880D, 0xF },
        { 0xA9A7, 0 } };
    static const u32 rest[][2] = {
        { 0xA00E, 0 }, { 0xA00F, 0 }, { 0x8898, 0 }, { 0x8094, 0 }, { 0x8870, 0 },
        { 0x8090, 0x2010 },                                                    /* no culling: uno3d has done it       */
        { 0x8000, 0xE2 },                                                      /* nearer than 0 is kept, as 0         */
        { 0x9108, 3 }, { 0x9981, 3 }, { 0x9980, 0 }, { 0x9107, 0 }, { 0x8091, 0xFFC00001 }, { 0x8092, 0x10 },
        { 0x8A00, 0 }, { 0x8A10, 0 }, { 0x8A20, 0 }, { 0x8A30, 0 }, { 0x8095, 0 }, { 0x8096, 0 }, { 0x8097, 0 },
        { 0x8860, 0 }, { 0x8861, 0 }, { 0x8862, 0 }, { 0x8863, 0 }, { 0x8880, 0 }, { 0x8115, 0 }, { 0x8888, 0 },
        { 0x8889, 0 }, { 0x8887, 0 }, { 0x8871, 0x47 }, { 0x8114, 1 }, { 0x8878, 0 }, { 0x8879, 0 },   /* depth: less  */
        { 0x80A4, 0 }, { 0x8804, 0 }, { 0xB304, 0 }, { 0xA989, 0x100 }, { 0x8865, 0xFFFF0100 }, { 0x8820, 0x780 },
        { 0x8821, 0 }, { 0xA98D, 1 }, { 0x880C, 1 }, { 0xA013, 24 }, { 0xA090, 0xC7400000 }, { 0xA091, 1 },
        { 0xA092, 0xC7400180 }, { 0xA093, 1 }, { 0x80A0, 2 } };
    u32 corner = XY(g_3w - 1, g_3h - 1), i;
    float hw = (float)g_3w / 2, hh = (float)g_3h / 2;

    TABLE(fixed);
    for (i = 1; i < 8; i++) { reg(0x8822 + 8 * i, 0); reg(0xA996 + i, 0); }
    regs(0x80F0, 2); out(0); out(corner);
    regs(0x80B0, 2); out(0); out(corner);
    regs(0x80D0, 2); out(0); out(corner);
    /* the colour picture and the depth buffer */
    regs(0x8822, 6); out(F_RGBA); out(pitch / 64); out(pitch * lines / 64); out64(P_COLOR); out(0);
    reg(0xA996, 0x30);
    regs(0x8872, 6); out(4); out(pitch / 64); out(pitch * lines / 64); out64(P_DEPTH); out(0);
    op(CP_MARKER, 1); out(1);
    op(0x1D, 1); out(0);
    op(0x64, 1); out(1);
    op(0x63, 1); out(0);

    reg(0xA800, 0x00100180); reg(0xA824, 1); reg(0xA81B, 0); regs(0xA81C, 2); out64(VS_AT);
    TABLE(vs);
    op(CP_LOAD_GEOM, 3); out(0x00620000); out64(VS_AT);
    op(CP_LOAD_GEOM, 7); out(0x00604001); out(0); out(0); out(fbits(1.0f / 255.0f)); out(0); out(0); out(0);
    reg(0xA980, 0x81500100); reg(0xAB05, 1); reg(0xA982, 0); regs(0xA983, 2); out64(PS_AT);
    TABLE(ps);
    op(CP_LOAD_FRAG, 3); out(0x00720000); out64(PS_AT);
    op(CP_LOAD, 7); out(0x01384000); out(0); out(0);
    out(fbits(1.0f / hw)); out(fbits(1.0f / hh)); out(fbits(-1.0f)); out(fbits(-1.0f));
    regs(0x8010, 6); out(fbits(hw)); out(fbits(hw)); out(fbits(hh)); out(fbits(hh)); out(0); out(fbits(1.0f));
    regs(0x8070, 2); out(0); out(fbits(1.0f));
    regs(0x88C0, 2); out(0); out(fbits(1.0f));
    reg(0x8006, guard(g_3w) | guard(g_3h) << 10);
    TABLE(rest);
    regs(0xA010, 3); out64(PA(g_m) + M_VERT); out((u32)g_3n * 72);
}

/* Draw it all and copy the picture out: w x h pixels, 0xAABBGGRR. 0 = the GPU died. */
int q8b_gpu_3d_end(unsigned *dst)
{
    u32 pitch = (((u32)g_3w + 63) & ~63u) * 4, lines = ((u32)g_3h + 15) & ~15u;
    u32 c[4] = { 0, 0, 0, 255 }, z[4] = { 0x3F800000, 0, 0, 0 };
    int y;
    if (g_up <= 0) return 0;
    if (!rd(VS_AT)) { memcpy((void *)(UINTN)VS_AT, k_vs, sizeof k_vs); memcpy((void *)(UINTN)PS_AT, k_ps, sizeof k_ps); }
    for (y = 0; y < 3; y++) c[y] = g_3clear >> (8 * y) & 255;
    if (!cmd_begin()) return 0;
    common_state();
    regs(0x840A, 2); out(0); out(XY(g_3w - 1, g_3h - 1));
    fill(0x00F03080, 0xF180, c, F_RGBA, P_COLOR, pitch, g_3w, g_3h);
    flush_color(); event(0x19); op(CP_WFI, 0);
    fill(0x04F04A80, 0xF250, z, F_Z32_TILED, P_DEPTH, pitch, g_3w, g_3h);
    flush_color(); flush_depth(); event(0x18); event(0x19); op(CP_WFI, 0);
    if (g_3n) {
        draw_state(pitch, lines);
        op(CP_DRAW, 3); out(0x00000D84); out(1); out((u32)g_3n * 3);
        flush_color(); flush_depth();
    }
    if (!wait_fence(cmd_run())) return 0;
    for (y = 0; y < g_3h; y++) memcpy(dst + (long)g_3w * y, (void *)(UINTN)(P_COLOR + pitch * (u32)y), (size_t)g_3w * 4);
    return 1;
}

/* Off the bus before a reset, also when the GPU has stopped answering: a reset in the
 * middle of one of its memory accesses is not worth finding out about. */
void q8b_gpu_stop(void)
{
    if (g_up > 0) wait_fence(g_fence);
    g_up = -1;
    if (g_live > 1) {                           /* registers of the GX half: only with it on */
        g_wr(0x808, 0);                         /* the CP stops reading commands       */
        g_wr(0x16, 1);      wait_gpu(0x17, 1, 1, 2000);        /* no new requests from inside */
        g_wr(0x3C45, 1);    wait_gpu(0x3C46, 1, 1, 2000);      /* nor from the bus port       */
        g_wr(0x3C45, 3);    wait_gpu(0x3C46, 2, 2, 2000);      /* and none outstanding        */
    }
    if (g_live) { g_wr(0x1F800, 1); barrier(); (void)g_rd(0x1F800); }         /* GMU in reset  */
    g_live = 0;
}
