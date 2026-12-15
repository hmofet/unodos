/* q8b/entropy.c - the TLS_ENT_PLATFORM primitives for tls_entropy.c.
 *
 * The hardware source is the firmware's EFI_RNG_PROTOCOL (the SoC's own
 * generator). If it is missing or stops answering, tls_entropy.c falls back to
 * its jitter source and that source's health test, and refuses if that fails.
 */
#include "q8b.h"

typedef struct Q_RNG {
    void *GetInfo;
    EFI_STATUS (*GetRNG)(struct Q_RNG *, EFI_GUID *, UINTN, UINT8 *);
} Q_RNG;

static Q_RNG *rng(void)
{
    static EFI_GUID g = { 0x3152bca5, 0xeade, 0x433d,
                          { 0x86, 0x2e, 0xc0, 0x1c, 0xdc, 0x29, 0x1f, 0x44 } };
    static Q_RNG *p;
    static int tried;
    if (!tried) {
        EFI_SYSTEM_TABLE *st = (EFI_SYSTEM_TABLE *)uno_pc64_st();
        if (!st) return 0;
        tried = 1;
        if (st->BootServices->LocateProtocol(&g, 0, (void **)&p) != EFI_SUCCESS) p = 0;
    }
    return p;
}

unsigned long long tls_ent_plat_ticks(void);
int tls_ent_plat_rng(unsigned long long *out);
int tls_ent_plat_has_rng(void);

unsigned long long tls_ent_plat_ticks(void)
{
    unsigned long long v;
    __asm__ volatile ("isb\n\tmrs %0, cntvct_el0" : "=r"(v));
    return v;
}

int tls_ent_plat_rng(unsigned long long *out)
{
    static unsigned long long pool[32];          /* one firmware call per 256 bytes */
    static unsigned left;
    if (!left) {
        Q_RNG *r = rng();
        if (!r || r->GetRNG(r, 0, sizeof pool, (UINT8 *)pool) != EFI_SUCCESS) return 0;
        left = 32;
    }
    *out = pool[--left];
    pool[left] = 0;                              /* never hand a word out twice */
    return 1;
}

int tls_ent_plat_has_rng(void) { return rng() != 0; }
