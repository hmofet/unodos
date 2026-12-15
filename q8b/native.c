/* q8b/native.c - pc64_native.h for a machine that keeps its firmware.
 *
 * pc64_native.c is x86 ports and the TSC. This file answers the same header
 * from the Arm generic timer and UEFI runtime services, and adds the per-frame
 * hook that keeps the firmware watchdog from expiring while the shell runs.
 */
#include "q8b.h"
#include "adsp.h"
#include "gpu.h"
#include "../pc64/pc64_native.h"
#include "../pc64/pc64_fs.h"

void uno_fat_sync(void);
EFI_STATUS efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable);

/* ---- entry ---------------------------------------------------------------- */
EFI_HANDLE q8b_image;
/* cpu.s calls this from q8b_entry, on the kernel's own stack */
EFI_STATUS q8b_start(EFI_HANDLE ih, EFI_SYSTEM_TABLE *st);
EFI_STATUS q8b_start(EFI_HANDLE ih, EFI_SYSTEM_TABLE *st)
{
    /* the one line that turns a firmware crash address into a function: subtract
     * this, add 0x140000000, look in the disassembly */
    static CHAR16 l[] = { 'i','m','a','g','e',' ','0','0','0','0','0','0','0','0','0','0','\r','\n',0 };
    extern char __ImageBase[];
    unsigned long long b = (unsigned long long)(UINTN)__ImageBase;
    int i;
    for (i = 15; i >= 6; i--, b >>= 4) l[i] = (CHAR16)"0123456789ABCDEF"[b & 15];
    st->ConOut->OutputString(st->ConOut, l);
    q8b_image = ih;
    return efi_main(ih, st);
}

/* ---- time ----------------------------------------------------------------- */
/* Reported in NANOSECONDS, not counts. The kernel divides by a whole number of
 * "cycles per microsecond", and 19.2 MHz is not one: 19 would run every clock
 * 1% off. Nanoseconds make that number exactly 1000. */
static unsigned long long cnt(void)
{
    unsigned long long v;
    __asm__ volatile ("isb\n\tmrs %0, cntvct_el0" : "=r"(v));
    return v;
}
static unsigned long long freq(void)
{
    static unsigned long long f;
    if (!f) {
        __asm__ volatile ("mrs %0, cntfrq_el0" : "=r"(f));
        if (!f) f = 19200000ull;
    }
    return f;
}

unsigned long long uno_native_rdtsc(void)
{
    unsigned long long c = cnt(), f = freq();
    return (c / f) * 1000000000ull + (c % f) * 1000000000ull / f;
}
unsigned long long q8b_ms(void) { return uno_native_rdtsc() / 1000000ull; }

/* the kernel's calibration against Stall() is ignored: CNTFRQ is exact */
void uno_native_tsc_set(unsigned long long c) { (void)c; }
int  uno_native_tsc_ok(void) { return 1; }
unsigned long long uno_native_tsc_per_us(void) { return 1000; }

/* Wait in WFE, woken by the timer's event stream, so an idle desktop does not
 * hold a core at full speed. Bit 9 of the counter gives an event about every
 * 53 us at 19.2 MHz; anything shorter spins. */
static void event_stream_on(void)
{
    static int on;
    unsigned long long v;
    if (on) return;
    on = 1;
    __asm__ volatile ("mrs %0, cntkctl_el1" : "=r"(v));
    v &= ~((0xFull << 4) | (1ull << 3));
    v |= (9ull << 4) | (1ull << 2);              /* EVNTI = 9, EVNTEN */
    __asm__ volatile ("msr cntkctl_el1, %0\n\tisb" : : "r"(v));
}
void uno_native_delay_us(unsigned long us)
{
    unsigned long long end = uno_native_rdtsc() + (unsigned long long)us * 1000ull, now;
    event_stream_on();
    while ((now = uno_native_rdtsc()) < end) {
        if (end - now > 120000ull) __asm__ volatile ("wfe");
        else                       __asm__ volatile ("yield");
    }
}

/* ---- wall clock ------------------------------------------------------------ */
typedef struct {
    UINT16 Year; UINT8 Month, Day, Hour, Minute, Second, Pad1;
    UINT32 Nanosecond; short TimeZone; UINT8 Daylight, Pad2;
} Q_TIME;

static EFI_SYSTEM_TABLE *st_(void) { return (EFI_SYSTEM_TABLE *)uno_pc64_st(); }
/* the runtime table, as far as this file reads it */
typedef struct {
    EFI_TABLE_HEADER Hdr;
    EFI_STATUS (*GetTime)(Q_TIME *, void *);
    EFI_STATUS (*SetTime)(Q_TIME *);
    void *wake[2], *virt[2], *vars[3], *mono;
    void (*ResetSystem)(int type, EFI_STATUS st, UINTN n, void *data);
} Q_RT;
static Q_RT *rt(void) { return (Q_RT *)st_()->RuntimeServices; }

int uno_native_rtc_read(int *y, int *mo, int *d, int *h, int *mi, int *s)
{
    /* The shell asks every frame and the firmware's answer is not free. Ask
     * once a second and answer from memory in between. */
    static Q_TIME t;
    static unsigned long long at;
    static int ok;
    unsigned long long now = q8b_ms();
    if (!st_() || !rt()->GetTime) return 0;
    if (!ok || now - at >= 1000) {
        ok = rt()->GetTime(&t, 0) == EFI_SUCCESS && t.Year >= 1998;
        at = now;
    }
    if (!ok) return 0;
    if (y)  *y  = t.Year;               /* callers pass 0 for what they skip */
    if (mo) *mo = t.Month;
    if (d)  *d  = t.Day;
    if (h)  *h  = t.Hour;
    if (mi) *mi = t.Minute;
    if (s)  *s  = t.Second;
    return 1;
}
int uno_native_rtc_write(int y, int mo, int d, int h, int mi, int s)
{
    Q_TIME t;
    if (!st_() || !rt()->GetTime || !rt()->SetTime) return 0;
    /* start from the current value so the time zone fields survive */
    if (rt()->GetTime(&t, 0) != EFI_SUCCESS) return 0;
    t.Year = (UINT16)y; t.Month = (UINT8)mo; t.Day = (UINT8)d;
    t.Hour = (UINT8)h; t.Minute = (UINT8)mi; t.Second = (UINT8)s; t.Nanosecond = 0;
    return rt()->SetTime(&t) == EFI_SUCCESS;
}

/* ---- reset ----------------------------------------------------------------- */
int  uno_native_reset_try(void) { return 0; }        /* no chipset register    */
void uno_native_kbd_reset_pulse(void) { }            /* no i8042               */
void uno_native_reset(void)
{
    uno_fat_sync();
    uno_snd_port_stop();
    q8b_gpu_stop();
    q8b_snp_close();
    rt()->ResetSystem(0 /* EfiResetCold */, 0, 0, 0);
    for (;;) __asm__ volatile ("wfi");
}

/* ---- the firmware watchdog --------------------------------------------------
 * This board is normally headless, and Windows is first in its boot order. So
 * a hang must end in a reset, not in a visit: the firmware's own watchdog is
 * kept armed and pushed back from everything that proves the shell is alive.
 * The period has to outlast the longest frame a healthy shell can spend (a
 * page load with slow TLS is the worst), hence minutes, not seconds. */
#define WD_SECONDS 240
void q8b_watchdog_pet(void)
{
    static unsigned long long last;
    unsigned long long now = q8b_ms();
    if (q8b_guard_on()) { last = 0; return; }    /* urc.c owns the deadline now */
    if (last && now - last < 5000) return;
    last = now;
    st_()->BootServices->SetWatchdogTimer(WD_SECONDS, 0x1D05, 0, 0);
}

/* uefi_main.c calls this from uno_pc64_poll (the UNO_PORT_POLL seam), which
 * every loop in the system runs through: the shell, the modal sheets and the
 * classic apps. */
void uno_port_poll(void);
void uno_port_poll(void)
{
    static int gpu;
    q8b_watchdog_pet();
    q8b_urc_tick();
    if (!gpu && uno_fs_volumes() > 1) { gpu = 1; q8b_gpu_start(); }    /* its firmware is on the stick */
}

/* ---- hardware this machine does not have ------------------------------------ */
unsigned uno_native_port_in(unsigned port, int width)
{ (void)port; return width == 1 ? 0xFFu : width == 2 ? 0xFFFFu : 0xFFFFFFFFu; }
void uno_native_port_out(unsigned port, int width, unsigned val)
{ (void)port; (void)width; (void)val; }

int  uno_ps2_present(void) { return 0; }
int  uno_ps2_init(void) { return 0; }
void uno_ps2_status(int *kbd, int *aux, int *auxport, int *auxid)
{
    if (kbd) *kbd = 0;
    if (aux) *aux = 0;
    if (auxport) *auxport = 0;
    if (auxid) *auxid = -1;
}
void uno_ps2_pump(void) { }
int  uno_ps2_next_key(int *a, int *b, int *c) { (void)a; (void)b; (void)c; return 0; }
int  uno_ps2_next_key2(int *a, int *b, int *c) { (void)a; (void)b; (void)c; return 0; }
int  uno_ps2_mods(void) { return 0; }
int  uno_ps2_keys_held(void) { return 0; }
int  uno_ps2_mouse(int *a, int *b, int *c) { (void)a; (void)b; (void)c; return 0; }
int  uno_ps2_mouse_wheel(void) { return 0; }
