/* ===========================================================================
 * UnoDOS/pc64 platform layer (UEFI) - GOP present + firmware input.
 *
 * The modern-PC analogue of the family's firmware-hosted worlds: the Pi asks
 * the VideoCore firmware for a framebuffer, the PowerPC Mac asks Open
 * Firmware, and pc64 asks UEFI - GOP hands the kernel a linear 32bpp
 * framebuffer, Simple Text Input (Ex) hands it the keyboard, and the
 * Simple/Absolute Pointer protocols hand it mice/tablets where the firmware
 * binds them. Boot services stay alive - UEFI *is* this port's BIOS, exactly
 * the role INT 10h/13h/15h play for the 16-bit x86 reference.
 * ExitBootServices + native xHCI/NVMe/e1000 drivers are the documented
 * driver tail, not a bring-up requirement.
 *
 * The portable core (unodos.c, -Dmain=uno_main) drives three hooks:
 *   uno_pc64_init()    - GOP geometry (native mode KEPT - see below),
 *                        driver connect sweep, input protocols.
 *   uno_pc64_poll()    - keyboard + every pointer instance -> shim events.
 *   uno_pc64_present() - the 640x480 software fb, integer-SCALED and centred
 *                        into the native mode, cursor composited at fb
 *                        resolution; ~60Hz Stall pacing.
 *
 * Real-hardware lessons baked in (first validated on a Lenovo X1 Carbon G8):
 *   - NO SetMode at boot: laptop eDP panels accept 640x480 at the API level
 *     and then stop scanning out. The native mode is the only safe mode; the
 *     desktop scales by integer factors instead (F9 cycles, F10 cycles GOP
 *     modes for external monitors).
 *   - NO port-0x402 debug writes unless -DUNO_DBGCON: legacy-port I/O can be
 *     SMM-trapped, and a firmware SMI handler that mishandles it hangs the
 *     machine. QEMU-only plumbing must never run on metal.
 *   - Input drains are BUDGETED: firmware exists whose ReadKeyStrokeEx
 *     returns SUCCESS forever with phantom keystroke data.
 *
 * Audio is the PC speaker: PIT channel 2 via port I/O - the same square-wave
 * voice as the x86 reference kernel's API 41/42.
 * ===========================================================================
 */
#include "uefi.h"
#include "fb.h"
#include "mac_compat.h"
#include "i2c_hid.h"        /* native I2C-HID trackpad + keyboard */
#include "usbhid.h"         /* native USB HID kbd/mouse (inert unless -DUNO_XHCI) */
#include "usbmsc.h"         /* native USB mass storage (F8: USB boot + detach) */
#include "usbboot.h"        /* ...and whether THIS machine's boot stick survives */
#include "unolog.h"        /* the power chain must reach the disk (F14) */
#include "xhci.h"           /* pre-detach controller inventory (config space only) */
#include "detachgate.h"     /* ...and whether its keyboard and pointer do too */
#include "uno_devmgr.h"     /* unodevices: enumerate + bind (phases 2, 4) */
#include "pc64_mtrr.h"      /* P3 opt-in: WC framebuffer MTRR rebuild */
#include "unovirt.h"        /* unovirt: can this machine host a guest at all */
#include <string.h>         /* memcpy (freestanding, from pc64_libc.c) */
#include "fat.h"            /* native block + FAT stack bring-up */
#include "blkdev.h"
#include "pc64_fs.h"        /* uno_fs_volumes/remap (the M3 detach dance) */
#include "unosecure.h"      /* security subsystem bring-up (unosec_boot) */
#include "unoscript.h"      /* scripting runtime bring-up (unoscript_boot) */
#include "pc64_native.h"    /* TSC/CMOS/PS2/CF9 - life after ExitBootServices */
#include "bootinfo.h"       /* legacy-BIOS boot: what stage2 left us */
#include "snd_pcm.h"        /* sampled audio: HD Audio / AC'97 PCM ring */
#ifdef UNO_ACPI
#include "acpi_host.h"      /* AML interpreter bring-up (battery/lid via unoacpi) */
#endif
#include "uno_debug.h"      /* debug build: crash reports / watchdog / HUD
                               (every hook compiles away without -DUNO_DEBUG) */
#include "uno_hw_wdt.h"     /* PCH TCO hardware-watchdog backstop (selftest hook) */

int uno_main(void);                 /* the portable core (-Dmain=uno_main) */
void uno_screen_changed(void);      /* core hook: resolution changed (unodos.c) */

/* ---- UEFI runtime services (uefi.h leaves RuntimeServices void*) ---------- */
typedef struct {
    UINT16 Year; UINT8 Month, Day, Hour, Minute, Second, Pad1;
    UINT32 Nanosecond; short TimeZone; UINT8 Daylight, Pad2;
} EFI_TIME;
typedef enum { EfiResetCold, EfiResetWarm, EfiResetShutdown, EfiResetPlatformSpecific } EFI_RESET_TYPE;
typedef struct {
    UINT8 Hdr[24];
    EFI_STATUS (*GetTime)(EFI_TIME *, void *);
    EFI_STATUS (*SetTime)(EFI_TIME *);
    void *GetWakeupTime, *SetWakeupTime, *SetVirtualAddressMap, *ConvertPointer;
    void *GetVariable, *GetNextVariableName, *SetVariable, *GetNextHighMonotonicCount;
    void (*ResetSystem)(EFI_RESET_TYPE, EFI_STATUS, UINTN, void *);
} EFI_RUNTIME_SERVICES;

/* the RUNTIME desktop size (fb.h's FB_W/FB_H resolve to these on pc64) */
int uno_fb_w = 640, uno_fb_h = 480;

/* ---- firmware handles ---------------------------------------------------- */
static EFI_SYSTEM_TABLE                  *gST;
static EFI_BOOT_SERVICES                 *gBS;
static EFI_GRAPHICS_OUTPUT_PROTOCOL      *gGop;
static EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL *gKeyEx;

/* every pointer instance the firmware exposes (ThinkPads publish several:
   TrackPoint, touchpad, USB mice - polling just one misses the live one) */
#define MAXPTR 4
static EFI_SIMPLE_POINTER_PROTOCOL   *gPtr[MAXPTR];
static EFI_ABSOLUTE_POINTER_PROTOCOL *gAbs[MAXPTR];
static int gNPtr, gNAbs;
static int gAccX[MAXPTR], gAccY[MAXPTR];    /* sub-pixel remainders per device */
/* last raw absolute position per instance, so a firmware that reports SUCCESS
 * with unchanged coordinates cannot pass as movement - see the pointer loop */
static UINT64 gAbsLastX[MAXPTR], gAbsLastY[MAXPTR];
static unsigned char gAbsSeen[MAXPTR];
static int gAccZ[MAXPTR];                   /* sub-notch wheel remainder       */

/* ---- present-target geometry ---------------------------------------------
 * The desktop framebuffer (uno_fb_w x uno_fb_h) is FRACTIONALLY scaled to
 * FILL the panel - nearest-neighbour, aspect preserved, centred - so a low
 * desktop resolution fills the screen (a big chunky UI) instead of sitting in
 * a small letterboxed box. gColMap/gRowMap are the per-output-pixel source
 * indices; gOutW x gOutH is the filled region at gOffX,gOffY. */
#define GROW_W  3840                /* output-row ceiling (4K-wide panels) */
#define BLT_BAND_H 32               /* Blt present: rows coalesced per Blt() */
#define GROW_H  2160
static volatile UINT32 *gVram;      /* GOP linear framebuffer (when usable) */
static UINT32 gStride;              /* pixels per scan line */
static UINT32 gModeW, gModeH;       /* native mode geometry */
static UINT32 gOffX, gOffY;         /* centring offset of the filled desktop */
static int    gOutW, gOutH;         /* filled (scaled) desktop size on the panel */
static int    gSwapRB;              /* output wants BGRX (Blt always does) */
static int    gUseBlt;              /* no usable linear FB: present via Blt() */
static UINT32 gRow[GROW_W];         /* one scaled output row */
static fb_px  gCurRow[FB_MAX_W];    /* cursor-composited fb row */
static int    gColMap[GROW_W];      /* output col -> source col */
static short  gRowMap[GROW_H];      /* output row -> source row */
static int    gLowres;              /* fullscreen 3D is running at 1/4 x 1/4  */
/* Present via Blt() because it is FASTER, not because we have to.
 *
 * Deliberately separate from gUseBlt (which means "no usable linear fb"): the
 * detach gate keys off gUseBlt, and a machine that merely prefers Blt for speed
 * still has a linear framebuffer and is still detach-eligible. Blt needs boot
 * services, so this is cleared on detach. Measured on the X13 Yoga: Blt
 * 106 161 KB/s vs direct stores 26 057 KB/s - 4x, because the firmware blitter
 * DMAs past the uncached-framebuffer problem that costs us the whole frame. */
static int    gBltFast;

/* Is this machine's framebuffer uncached-class?
 *
 * Measured once, by timing a short write burst to VRAM against the same burst
 * to RAM. Every machine tested (Surface, X1 Carbon, X13 Yoga, Latitude) has the
 * fb under a UC MTRR, where VRAM runs ~100000x slower than RAM - so the answer
 * decides whether writing more pixels is nearly free or is the entire frame.
 * The burst lands in row 0, which apply_desktop clears immediately afterwards,
 * so it leaves nothing on screen (unlike the boot-env bench - see F10). */
static int uno_pc64_fb_is_slow(void)
{
    static int slow = -1;
    static volatile UINT32 scratch[4096];
    if (slow >= 0) return slow;
    slow = 0;
    if (!gUseBlt && gVram && gStride >= 4096) {
        unsigned long long t0, tv, tr;
        int i;
        t0 = uno_native_rdtsc();
        for (i = 0; i < 4096; i++) gVram[i] = 0;
        tv = uno_native_rdtsc() - t0;
        t0 = uno_native_rdtsc();
        for (i = 0; i < 4096; i++) scratch[i] = 0;
        tr = uno_native_rdtsc() - t0;
        if (tr == 0) tr = 1;
        slow = (tv / tr) > 20;          /* >20x slower than RAM = uncached */
    }
    return slow;
}
static unsigned char gDirtyRow[FB_MAX_H];   /* per-source-row dirty flags */
/* Per-row CHANGED-COLUMN EXTENT.  Metal measurement (X13 Yoga): rendering a
 * frame costs ~3 ms, pushing it to VRAM costs ~250 ms - the framebuffer is
 * uncached on every machine tested, so the only thing that matters is how many
 * bytes we write.  Repainting a whole 1920 px row because a caret blinked was
 * the single biggest avoidable cost, so track the span that actually changed.
 * The compare pass already reads every pixel, so this is close to free. */
static short gDirtyX0[FB_MAX_H], gDirtyX1[FB_MAX_H];

/* dirty-row shadow: present writes VRAM only for rows that changed since the
   last frame. Full-screen VRAM rewrites are what made the first metal build's
   frame loop (and with it the input poll rate) crawl - the desktop is almost
   entirely static frame-to-frame. */
static fb_px gShadow[FB_BUF_PIX];
static int   gShadowValid;

/* scene snapshot for the rubber-band window drag: while a drag is live the
   underlying desktop/windows don't change, so we render the scene once, snapshot
   it here, and each frame restore it + redraw the moving outline instead of
   re-running the (expensive, alpha-blend heavy) full-scene painter. */
static fb_px gScene[FB_BUF_PIX];
void uno_pc64_scene_save(void)
{ memcpy(gScene, fb, (size_t)FB_W * (size_t)FB_H * sizeof(fb_px)); }
void uno_pc64_scene_restore(void)
{ memcpy(fb, gScene, (size_t)FB_W * (size_t)FB_H * sizeof(fb_px)); }

/* ---- cursor state --------------------------------------------------------- */
static int g_cx = 320, g_cy = 240;      /* re-clamped when geometry is set */
static int g_have_pointer = 0;
/* Mouse-wheel notches accumulated by poll_pointer, drained by the shell into
 * UI_EV_WHEEL. Positive = scrolled DOWN (toward the user), the direction unoui
 * expects. Every pointer path feeds it: the firmware Simple Pointer's Z axis
 * before detach, and the native PS/2 + USB HID mice after. */
static int g_wheel_acc = 0;
static int g_prev_mb = 0;
/* Trackpad pointer speed, as a percentage: 100 means a full swipe of the pad
 * moves the cursor half a screen, 300 means one and a half. Adjustable from
 * the Control Panel because the right value depends on the pad's physical size
 * versus the panel's, which no amount of reading the HID descriptor tells you. */
static int g_ptr_speed = 300;
void uno_pc64_pointer_speed(int pct)
{ g_ptr_speed = pct < 25 ? 25 : (pct > 800 ? 800 : pct); }
int  uno_pc64_pointer_speed_get(void) { return g_ptr_speed; }

/* ---- port I/O (PC speaker) ------------------------------------------------ */
#if defined(__x86_64__)
#define CPU_HALT()     __asm__ volatile ("hlt")
#define CPU_HALT_OFF() __asm__ volatile ("cli; hlt")
static inline void outb(unsigned short port, unsigned char v)
{ __asm__ volatile ("outb %0, %1" : : "a"(v), "Nd"(port)); }
static inline unsigned char inb(unsigned short port)
{ unsigned char v; __asm__ volatile ("inb %1, %0" : "=a"(v) : "Nd"(port)); return v; }
#else
/* AArch64 (q8b/): no port space, so the speaker is silent by construction */
#define CPU_HALT()     __asm__ volatile ("wfi")
#define CPU_HALT_OFF() __asm__ volatile ("wfi")
static inline void outb(unsigned short port, unsigned char v) { (void)port; (void)v; }
static inline unsigned char inb(unsigned short port) { (void)port; return 0; }
#endif

/* ---- debug log: QEMU debugcon (port 0x402) - METAL-UNSAFE, opt-in only ---- */
#ifdef UNO_DBGCON
static void dbg_puts(const char *s)
{
    while (*s) outb(0x402, (unsigned char)*s++);
}
#else
static void dbg_puts(const char *s) { (void)s; }
#endif

/* ---- boot-time text diagnostics ------------------------------------------ */
static void con_puts(const char *s)
{
    CHAR16 w[96]; int i;
    if (!gST || !gST->ConOut) return;
    for (i = 0; s[i] && i < 94; i++) w[i] = (CHAR16)(unsigned char)s[i];
    w[i] = 0;
    gST->ConOut->OutputString(gST->ConOut, w);
}

/* ===========================================================================
 * efi_main - the PE entry
 * ======================================================================== */
static EFI_HANDLE gIH;                  /* our image handle (installer needs it) */
static int gDetached;                   /* 1 after ExitBootServices (M3)        */
/* Non-NULL on a legacy-BIOS boot: the block stage2 left at BOOTINFO_ADDR.
 *
 * It doubles as the "which front end started this machine" flag, and reads
 * throughout this file as exactly that. A BIOS boot is a machine that was
 * DETACHED FROM BIRTH - gST is NULL, gDetached is 1 before any code of ours
 * runs, and every firmware call in this file is skipped rather than replaced,
 * because there is nothing to replace it with and nothing that needs it. */
static const uno_bootinfo *gBI;
static int gDetachBlocked;              /* held attached to keep the pointer    */
static int gDetachStranded;             /* detached, but the system volume died */
static int gDbgArmedEarly;              /* the IDT/watchdog went up inside try_detach */
static int gNoWrite;                    /* DETACH.CFG: nowrite - skip post-detach telemetry */
static const char *gDetachWhy = "not evaluated";  /* the deciding gate, in words */
void *uno_pc64_st(void)           { return gST; }
/* The loader's block, or NULL on a UEFI boot. Consumers use it as BOTH the
 * data and the "am I on the BIOS path" test - there is no second flag to keep
 * in step with it. */
const uno_bootinfo *uno_pc64_bootinfo(void) { return gBI; }
void *uno_pc64_image_handle(void) { return gIH; }
int   uno_pc64_detached(void)     { return gDetached; }
/* Why this machine is, or is not, running on its own drivers.  Every gate in
 * try_detach() records its verdict here, so a glance at the System window
 * explains the machine instead of leaving "still attached" a mystery. */
void  uno_pc64_detach_status(int *blocked, int *stranded, const char **why)
{
    if (blocked)  *blocked  = gDetachBlocked;
    if (stranded) *stranded = gDetachStranded;
    if (why)      *why      = gDetachWhy;
}
/* input diagnostics for the System window: how many firmware pointer
 * instances the machine offered, and whether detach was held off to keep the
 * only working one alive. Until now nothing anywhere reported which pointer
 * path was actually live, which made the X1's dead trackpad undiagnosable. */
void  uno_pc64_ptr_status(int *nsimple, int *nabs, int *blocked)
{
    if (nsimple) *nsimple = gNPtr;
    if (nabs)    *nabs    = gNAbs;
    if (blocked) *blocked = gDetachBlocked;
}

EFI_STATUS efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable)
{
    (void)ImageHandle;
    gST = SystemTable;
    gIH = ImageHandle;
    gBS = SystemTable->BootServices;
#ifndef UNO_KEEP_FW_WATCHDOG
    gBS->SetWatchdogTimer(0, 0, 0, 0);
#else
    /* the port keeps the firmware watchdog armed and pets it from
     * uno_port_poll(): on a headless board a hang has to end in a reset */
    gBS->SetWatchdogTimer(UNO_KEEP_FW_WATCHDOG, 0x1D05, 0, 0);
#endif
    uno_dbg_early(SystemTable);     /* debug build: stash + log + fault hooks
                                       FIRST, so even init crashes report */
    con_puts("UnoDOS 3.1 / pc64: firmware handoff...\r\n");
    /* no banner hold - the graphical splash + loading bar takes over as soon as
       the fb is up (see platform_init / splash_step). */
    uno_main();
    return EFI_SUCCESS;
}

/* ===========================================================================
 * uno_bios_main - the legacy-BIOS entry, the sibling of efi_main.
 *
 * boot/bios_stage2.asm jumps here in long mode with the bootinfo block in RCX,
 * paging live, SSE enabled and a stack. There is no firmware: no boot services,
 * no runtime services, no console, no protocols. gST stays NULL, and gDetached
 * is set BEFORE anything else runs, because every `if (uno_pc64_detached())` in
 * the tree is already the correct test for "we are on our own" - this path just
 * arrives there at instruction one instead of after ExitBootServices.
 *
 * It cannot report a bad handoff. The video mode is whatever stage2 set, and if
 * the block is wrong we do not know where the framebuffer is; there is no
 * console left to print on either, since the BIOS teletype died with real mode.
 * So a bad block halts, and the diagnosis is stage2's printed output on the
 * screen behind us. See boot/loadertest.c for the symptom table.
 * ======================================================================== */
/* Zero the parts of the image that exist in memory but not in the file.
 *
 * NOBODY ELSE WILL. A PE's .bss occupies no file bytes, and stage2 copies file
 * bytes - so on entry every zero-initialised static in this kernel holds
 * whatever the last thing to use that RAM left behind. That includes the 32 MB
 * heap array, every `static int` flag in every driver, and gBI itself. On the
 * UEFI path the firmware's loader does this; here it is ours to do, and it has
 * to happen before ANY static is read or written.
 *
 * The bounds come from the image's own PE headers, which stage2 loaded to
 * KERNEL_LIN along with everything else, so this needs no cooperation from the
 * build: each section is zeroed from the end of its file content to the end of
 * its virtual size, which is exactly the definition of .bss and also catches a
 * .data tail that the linker left uninitialised.
 */
static void bios_zero_bss(unsigned long long base)
{
    const unsigned char *img = (const unsigned char *)base;
    unsigned int pe, nsec, i, opt_size;
    const unsigned char *sec;
    if (img[0] != 'M' || img[1] != 'Z') return;
    pe = *(const unsigned int *)(img + 0x3C);
    if (*(const unsigned int *)(img + pe) != 0x00004550u) return;   /* 'PE\0\0' */
    nsec     = *(const unsigned short *)(img + pe + 6);
    opt_size = *(const unsigned short *)(img + pe + 20);
    sec = img + pe + 24 + opt_size;
    for (i = 0; i < nsec; i++, sec += 40) {
        unsigned int vsize = *(const unsigned int *)(sec + 8);
        unsigned int vaddr = *(const unsigned int *)(sec + 12);
        unsigned int rsize = *(const unsigned int *)(sec + 16);
        if (vsize > rsize) {
            unsigned char *p = (unsigned char *)(base + vaddr + rsize);
            unsigned int n = vsize - rsize;
            while (n--) *p++ = 0;
        }
    }
}

void uno_bios_main(const uno_bootinfo *bi);
void uno_bios_main(const uno_bootinfo *bi)
{
    /* FIRST, before any global is touched - including the ones this function
     * is about to write. `bi` is a register argument, so it survives. */
    bios_zero_bss(0x100000ull);

    if (!bi || bi->magic != BOOTINFO_MAGIC || bi->size < BOOTINFO_SIZE ||
        !bi->fb_addr || bi->fb_bpp != 32)
        for (;;) CPU_HALT_OFF();

    gBI = bi;
    gST = 0;
    gBS = 0;
    gIH = 0;
    gDetached = 1;                  /* native from reset, not after a handoff */

    uno_dbg_early(0);               /* stash + log + fault hooks, no firmware */
    uno_main();
    for (;;) CPU_HALT_OFF();
}

/* ===========================================================================
 * bring-up markers - the pc64 equivalent of the x86 boot chain's
 * diagnostic letters. Row 1 = init stages, row 2 = first-frame stages.
 * ======================================================================== */
static void stripe_at(UINT32 y0, int idx, UINT32 bgra)
{
    UINT32 x0 = (gModeW / 4) * idx, x1 = x0 + gModeW / 4, x, y;
    if (gUseBlt) {
        gGop->Blt(gGop, &bgra, EfiBltVideoFill, 0, 0, x0, y0, x1 - x0, 8, 0);
        return;
    }
    for (y = y0; y < y0 + 8; y++)
        for (x = x0; x < x1; x++) gVram[y * gStride + x] = bgra;
}
static void stage_stripe(int idx, UINT32 bgra)
{ stripe_at(0, idx, bgra); uno_pc64_delay_ms(250); }
static void stage_mark2(int idx, UINT32 bgra)
{ stripe_at(10, idx, bgra); }

/* ===========================================================================
 * boot splash + loading bar - the pc64 splash screen. Drawn into the software
 * fb and presented (same font + fill-scale path as the desktop), so it appears
 * centred and crisp on the panel. The four progress segments keep the old
 * bring-up meaning (GOP / drivers / input / ready) as red/green/cyan/white.
 * Requires the fb to exist, so it runs only after set_geometry().
 * ======================================================================== */
#define SPLASH_STEPS 4
static const char *g_splash_msg;
static const char *g_splash_note;   /* sticky: survives later splash_stage calls */
static void splash_draw(int done)
{
    int W = uno_fb_w, H = uno_fb_h, cx = W / 2, i;
    int barw = (W < 360) ? (W - 80) : 280, bx, by = H / 2 + 46, bh = 14, seg;
    int sc = (W >= 640) ? 4 : 3;
    fb_px segc[SPLASH_STEPS] = { FB_RGB(220,60,60), FB_RGB(70,200,90),
                                 FB_RGB(60,190,210), FB_RGB(240,240,245) };
    if (barw < 120) barw = 120;
    bx = cx - barw / 2; seg = barw / SPLASH_STEPS;
    /* backdrop: deep blue with a lighter upper band */
    fb_fill_rect(0, 0, W, H, FB_RGB(10, 14, 34));
    fb_fill_rect(0, 0, W, (H / 2) - 58, FB_RGB(16, 22, 54));
    /* the Uno-tile mark above the wordmark (matches the Start button) */
    { void pc64_start_logo(int x, int y, int size, fb_px fg);   /* pc64_icons */
      int u = 26;
      pc64_start_logo(cx - u / 2, H / 2 - 102, u, FB_RGB(238, 241, 250)); }
    /* wordmark + subtitle */
    { const char *t = "UnoDOS"; int tw = fb_text_w(t) * sc;
      fb_big_text(cx - tw / 2, H / 2 - 46, t, FB_RGB(255,255,255), -1, sc); }
    /* Which firmware started this machine. The same hardcoded "UEFI" the
     * System window carried until phase C - and the splash is the FIRST thing
     * a user sees, so it is the first chance to be wrong. */
    { const char *s = gBI ? "Modern PC world  -  x86-64 legacy BIOS"
                          : "Modern PC world  -  x86-64 UEFI";
      fb_text(cx - fb_text_w(s) / 2, H / 2 + 6, s, FB_RGB(150,170,225), -1); }
    { const char *s = "pc64   -   UnoDOS 3.1";
      fb_text(cx - fb_text_w(s) / 2, H / 2 + 22, s, FB_RGB(110,130,185), -1); }
#ifdef UNO_DEBUG
    /* Say WHICH build this is, right on the splash.  A machine with UnoDOS also
     * installed to its internal ESP offers a "UnoDOS" boot entry that looks
     * identical to booting the USB stick, so "is this actually the debug build
     * I just flashed?" was costing real test time. Now it is unmissable.
     * Note the clamp: centring goes NEGATIVE for a string wider than the
     * surface, and fb_text -> text_pen does `x << 6` (UB on negatives, F7). */
    { const char *s = "DEBUG / STRESS BUILD   " UNO_BUILD_ID;
      int x = cx - fb_text_w(s) / 2; if (x < 0) x = 0;
      /* BELOW the stage text. Layout stack: bar track by=H/2+46 h=14+borders
       * (to ~+62), the white "what's loading" stage line at by+bh+9 = +69
       * (to ~+85). The first F10 fix parked this at +68 - dead on top of the
       * stage line, so the two overprinted on every splash (Yoga report,
       * 2026-07-21). Keep a clear band under the stage text. */
      fb_text(x, H / 2 + 92, s, FB_RGB(255, 210, 90), -1); }
#endif
    /* loading bar: recessed track + filled coloured segments */
    fb_fill_rect(bx - 2, by - 2, barw + 4, bh + 4, FB_RGB(30, 38, 70));
    fb_frame_rect(bx - 2, by - 2, barw + 4, bh + 4, FB_RGB(70, 84, 130));
    fb_fill_rect(bx, by, barw, bh, FB_RGB(20, 26, 52));
    for (i = 0; i < done && i < SPLASH_STEPS; i++)
        fb_fill_rect(bx + i * seg + 1, by + 1, seg - 2, bh - 2, segc[i]);
    { const char *s = g_splash_msg ? g_splash_msg : "loading";
      fb_text(cx - fb_text_w(s) / 2, by + bh + 9, s, FB_RGB(120,138,185), -1); }
    /* A STICKY line, below the stage text, that later steps do NOT overwrite.
     *
     * The stage line is replaced by every step, which is right for progress
     * and wrong for a verdict: the USB takeover reports once, and if the
     * machine then wedges three steps later the operator is looking at the
     * step and has lost the report. On a detached machine with no serial, no
     * usable debug console and possibly no volume to log to, that report is
     * the entire diagnosis. So it is drawn every frame until something
     * replaces it deliberately. */
    if (g_splash_note) {
        /* BELOW the debug build banner at H/2+92, not between it and the stage
         * line. by+bh+9 = H/2+69 is the stage text (to ~+85) and the banner
         * runs to ~+108, so anything in that band overprints - which is the
         * exact mistake the banner's own comment records from the Yoga run.
         * by+bh+64 = H/2+124 is clear in both build flavours. */
        int x = cx - fb_text_w(g_splash_note) / 2; if (x < 0) x = 0;
        fb_text(x, by + bh + 64, g_splash_note, FB_RGB(150, 200, 255), -1);
    }
}
static void splash_step(int done, const char *msg)
{
    g_splash_msg = msg;             /* white "what's loading" text under the bar */
    splash_draw(done);
    uno_pc64_present();
    /* Just enough for the bar segment to register visually - the old 400/700 ms
     * put ~1.9 s of pure delay on every boot (four steps), independent of how
     * fast the hardware actually was. 100/150 ms keeps the bar legible. */
    uno_pc64_delay_ms(done >= SPLASH_STEPS ? 150 : 100);
}

/* Name the bring-up step currently running, under the loading bar.
 *
 * The stretch between bars 3 and 4 calls four drivers that all touch real
 * silicon - trackpad, storage, ACPI, audio - and on a laptop any of them can
 * be slow or wedge. With only a bar to look at, "stuck on cyan" narrows it to
 * those four and no further; debugcon is not usable here (SMM-trapped on the
 * X1), so the screen is the only channel. No Stall: this is nearly free. */
static void splash_stage(int done, const char *msg)
{
    g_splash_msg = msg;
    splash_draw(done);
    uno_pc64_present();
}

/* ===========================================================================
 * display geometry - FULL resolution support, panel-safe.
 *
 * The GOP mode is kept (or F10-selected); the DESKTOP RESOLUTION is derived
 * from it: at zoom z the desktop runs at (mode/z), pixel-replicated z x z to
 * fill the panel. Zoom 1 = a native-resolution desktop (maximum real
 * estate); max zoom = the classic chunky look (desktop >= 640x480). This is
 * how a fixed-mode eDP panel gets real resolution choice: the mode never
 * changes, the desktop's logical size does.
 * ======================================================================== */
/* read the active GOP mode's geometry and present path */
static void read_mode(void)
{
    /* BIOS boot: the mode was chosen and set by stage2 before long mode, and
     * cannot be renegotiated (INT 10h needs real mode, which is gone). The
     * loader recorded what it set; that IS the mode, for the whole boot. */
    if (gBI) {
        gModeW  = gBI->fb_width;
        gModeH  = gBI->fb_height;
        gStride = gBI->fb_pitch / 4;        /* the field is BYTES per line */
        gUseBlt = 0;                        /* there is no Blt without a GOP */
        /* VBE 32bpp is x8r8g8b8 - bytes B,G,R,X, i.e. red in bits 16-23 - and
         * fb_px is 0xAABBGGRR with red in bits 0-7, so the two are REVERSED and
         * the swizzle is required. The same layout arrives over GOP as
         * PixelBlueGreenRedReserved, which sets gSwapRB below for exactly this
         * reason. Getting this wrong is not subtle and it is not a crash: every
         * blue in the theme comes out orange (Aurora's #4C6EF5 accent renders
         * #F56E4C), which is what /try/ shipped with until 2026-08-19. The
         * stage stripes above are the proof it is x8r8g8b8: they write raw
         * 0x00RRGGBB into gVram on this very path and land the colour named. */
        gSwapRB = 1;
        gVram   = (volatile UINT32 *)(UINTN)gBI->fb_addr;
        if (gModeW > GROW_W) gModeW = GROW_W;
        if (gModeH > GROW_H) gModeH = GROW_H;
        return;
    }
    gModeW  = gGop->Mode->Info->HorizontalResolution;
    gModeH  = gGop->Mode->Info->VerticalResolution;
    gStride = gGop->Mode->Info->PixelsPerScanLine;
    gUseBlt = (gGop->Mode->Info->PixelFormat != PixelRedGreenBlueReserved8BitPerColor &&
               gGop->Mode->Info->PixelFormat != PixelBlueGreenRedReserved8BitPerColor)
              || gGop->Mode->FrameBufferBase == 0;
    gSwapRB = gUseBlt ||
              (gGop->Mode->Info->PixelFormat != PixelRedGreenBlueReserved8BitPerColor);
    gVram = (volatile UINT32 *)(UINTN)gGop->Mode->FrameBufferBase;
    if (gModeW > GROW_W) gModeW = GROW_W;
    if (gModeH > GROW_H) gModeH = GROW_H;
}

/* commit a desktop resolution: set the fb dims + the shim screen rect, then
   compute the FILL mapping (fractional nearest-neighbour, aspect preserved,
   centred) and the per-pixel source maps; clear the surface. */
static void apply_desktop(int fbw, int fbh)
{
    UINT32 sx, sy;
    int i;
    int oldw = uno_fb_w, oldh = uno_fb_h;
    if (fbw < 64) fbw = 64;  if (fbw > FB_MAX_W) fbw = FB_MAX_W;
    if (fbh < 48) fbh = 48;  if (fbh > FB_MAX_H) fbh = FB_MAX_H;
    uno_fb_w = fbw;
    uno_fb_h = fbh;

    /* Carry the pointer across the resize by POSITION ON THE PANEL, not by
     * coordinate. Every mode fills the same panel, so a coordinate means a
     * different physical place either side of a change, and only clamping it
     * (which is what this did) throws the pointer at an edge: coming DOWN from
     * 1024 to 512, anything past x=511 pins to 511, which is the far right of
     * the screen - and at a 2x fill-scale only a column or two of the cursor is
     * still on it, so it reads as a pointer that has vanished rather than
     * moved. Scaling keeps it under the same spot the user is looking at. */
    if (oldw > 0 && oldh > 0 && (oldw != fbw || oldh != fbh)) {
        g_cx = (int)(((long long)g_cx * fbw) / oldw);
        g_cy = (int)(((long long)g_cy * fbh) / oldh);
    }

#ifndef UNO_UUI
    /* tell the legacy Toolbox shim the screen size (unoui reads FB_W/FB_H) */
    qd.screenBits.bounds.left = 0;
    qd.screenBits.bounds.top = 0;
    qd.screenBits.bounds.right  = (short)uno_fb_w;
    qd.screenBits.bounds.bottom = (short)uno_fb_h;
#endif

    /* fill the panel, preserve aspect: scale = min(modeW/fbw, modeH/fbh),
       computed in 16.16 fixed point so the largest axis fills exactly */
    {
        unsigned long long sxf = ((unsigned long long)gModeW << 16) / (unsigned)fbw;
        unsigned long long syf = ((unsigned long long)gModeH << 16) / (unsigned)fbh;
        unsigned long long sc = (sxf < syf) ? sxf : syf;   /* fit */
        /* Integer-only zoom when upscaling: a fractional nearest-neighbour
         * upscale duplicates some source columns/rows and not others, which
         * mangles glyph stems (the "fuzzy Notepad" report - text shows it
         * worst). Flooring to a whole factor trades a small centred border
         * (gOffX/gOffY + the surface clear below already handle it) for
         * pixel-exact text at every panel resolution. */
        if (sc >= (1ULL << 16)) sc &= ~0xFFFFULL;
        /* LOW-RES ON AN UNCACHED FRAMEBUFFER: cap the upscale.
         *
         * uno_pc64_lowres() exists so 3D renders ~1/16 the pixels - but present
         * then scaled that back up and wrote the FULL panel to VRAM, so it cut
         * the 3 ms half of the frame and left the 250 ms half untouched. On a
         * machine whose framebuffer is uncached, VRAM bytes ARE the frame time,
         * so scaling up costs exactly what low-res was trying to save.
         * Present 1:1 (centred, letterboxed) instead: 16x fewer bytes. Machines
         * with a fast framebuffer keep filling the screen as before. */
        if (gLowres && uno_pc64_fb_is_slow()) sc = 1ULL << 16;
        gOutW = (int)(((unsigned long long)fbw * sc) >> 16);
        gOutH = (int)(((unsigned long long)fbh * sc) >> 16);
        if (gOutW > (int)gModeW) gOutW = gModeW;
        if (gOutH > (int)gModeH) gOutH = gModeH;
    }
    gOffX = (gModeW - (UINT32)gOutW) / 2;
    gOffY = (gModeH - (UINT32)gOutH) / 2;

    /* source-index maps (nearest neighbour) */
    for (i = 0; i < gOutW; i++) {
        int c = (int)(((long long)i * fbw) / gOutW);
        gColMap[i] = (c < fbw) ? c : fbw - 1;
    }
    for (i = 0; i < gOutH; i++) {
        int r = (int)(((long long)i * fbh) / gOutH);
        gRowMap[i] = (short)((r < fbh) ? r : fbh - 1);
    }

    gShadowValid = 0;               /* geometry changed: full rewrite */

    /* clear the whole surface (any residual border pixels) */
    if (gUseBlt) {
        UINT32 black = 0;
        gGop->Blt(gGop, &black, EfiBltVideoFill, 0, 0, 0, 0, gModeW, gModeH, 0);
    } else {
        for (sy = 0; sy < gModeH; sy++)
            for (sx = 0; sx < gModeW; sx++) gVram[sy * gStride + sx] = 0;
    }
    if (g_cx < 0) g_cx = 0;
    if (g_cx > uno_fb_w - 1) g_cx = uno_fb_w - 1;
    if (g_cy < 0) g_cy = 0;
    if (g_cy > uno_fb_h - 1) g_cy = uno_fb_h - 1;
}

/* Pick the faster present path by measuring both.
 *
 * Every machine tested leaves the framebuffer uncached, so CPU stores run at
 * 26-43 MB/s and present IS the frame (measured: 3 ms to render, 250 ms to
 * push). The firmware's Blt() may drive the GPU's DMA engine instead and skip
 * that entirely - on the X13 Yoga it measured 4x faster. Rather than assume
 * either way, time both over the same bytes and take the winner.
 *
 * Benches into the bottom rows, which are cleared immediately afterwards, so
 * nothing is left on screen (F10).  Requires boot services, so this runs once
 * during init and is undone by detach. */
static void choose_present_path(void)
{
    static UINT32 row[GROW_W];
    unsigned long long t0, td, tb;
    UINT32 x, y, top;
    int rows = 32;
#ifdef UNO_PRESENT_BLT
    /* The port has ruled direct stores out (q8b: the framebuffer's cache
     * attribute is the firmware's business, and a cached store need not reach
     * the panel). Blt() is the only path, so there is nothing to time. */
    gBltFast = 1;
    return;
#endif
    if (gUseBlt || !gVram || !gGop) return;      /* no choice to make */
    if (gModeH <= (UINT32)rows + 8 || gModeW > GROW_W) return;
    for (x = 0; x < gModeW; x++) row[x] = 0x00101010;
    top = gModeH - (UINT32)rows;

    t0 = uno_native_rdtsc();                     /* direct CPU stores */
    for (y = 0; y < (UINT32)rows; y++)
        for (x = 0; x < gModeW; x++) gVram[(top + y) * gStride + x] = row[x];
    td = uno_native_rdtsc() - t0;

    t0 = uno_native_rdtsc();                     /* ONE banded Blt, as present now does */
    { static UINT32 band[BLT_BAND_H * GROW_W];
      UINT32 by;
      for (by = 0; by < (UINT32)rows && by < BLT_BAND_H; by++)
          for (x = 0; x < gModeW; x++) band[by * gModeW + x] = row[x];
      gGop->Blt(gGop, band, EfiBltBufferToVideo, 0, 0, 0, top,
                gModeW, (UINTN)(rows < BLT_BAND_H ? rows : BLT_BAND_H),
                (UINTN)gModeW * 4); }
    tb = uno_native_rdtsc() - t0;

    /* Only switch on a decisive win - a marginal one is not worth changing the
     * path for, and Blt costs us the direct path once detached. */
    if (tb && td / tb >= 2) gBltFast = 1;

    { UINT32 black = 0;                          /* erase the bench band (F10) */
      gGop->Blt(gGop, &black, EfiBltVideoFill, 0, 0, 0, top, gModeW, rows, 0); }
    gShadowValid = 0;
}

/* boot / mode-change default: a chunky desktop (~half the panel) that fills
   the screen. Half-res on a 16:9 panel fills exactly (2x) with no borders and
   gives a comfortably large UI.

   UNO_DESKTOP_NATIVE=1 (build.sh: UNO_DESKTOP=native) starts at the panel's
   own size instead, so one desktop pixel is one panel pixel. That is the right
   default for an EMULATOR and the wrong one for a panel: half-res exists
   because a 13" 1920x1200 laptop at 1:1 draws a UI you have to lean into, and
   the machine cannot be zoomed by its viewer. A browser tab can be - and the
   surface it shows is otherwise a 2x upscale of a 640x512 desktop, so three
   quarters of the pixels it ships carry no information at all.

   Either way this is only the STARTING size: Control Panel > Display lists
   every standard resolution up to the fb ceiling and fill-scales whichever is
   chosen, so nothing here takes a choice away. */
static void set_geometry(int unused)
{
    (void)unused;
    read_mode();
#ifdef UNO_DESKTOP_NATIVE
    apply_desktop((int)gModeW, (int)gModeH);   /* 1:1 - apply_desktop caps at FB_MAX */
#else
    apply_desktop((int)(gModeW / 2), (int)(gModeH / 2));
#endif
}

/* ---- the Settings app's resolution list (KernelApi pc64 tail) ------------
   Standard desktop-OS resolutions filtered to the active mode + the fb
   ceiling, with the native/chunky sizes appended when the list misses them.
   Each entry applies at its best integer zoom, centred. */
typedef struct { short w, h; } ResEntry;
static const ResEntry kStdRes[] = {
    { 640,  480}, { 800,  600}, {1024,  768}, {1152,  864},
    {1280,  720}, {1280,  800}, {1280,  960}, {1280, 1024},
    {1366,  768}, {1440,  900}, {1600,  900}, {1600, 1200},
    {1680, 1050}, {1920, 1080}, {1920, 1200}
};
#define NSTDRES ((int)(sizeof kStdRes / sizeof kStdRes[0]))
static ResEntry gResList[NSTDRES + 2];
static int gResN;

static void res_add(short w, short h)
{
    int i;
    for (i = 0; i < gResN; i++)
        if (gResList[i].w == w && gResList[i].h == h) return;
    gResList[gResN].w = w; gResList[gResN].h = h; gResN++;
}

static void build_res_list(void)
{
    int i;
    short capW = (short)(gModeW > FB_MAX_W ? FB_MAX_W : gModeW);
    short capH = (short)(gModeH > FB_MAX_H ? FB_MAX_H : gModeH);
    gResN = 0;
    /* the chunky default (half the panel) first, then the standard list.
       Every entry is FILL-scaled to the panel, so all of them fill the
       screen - the list is just how big you want the UI. */
    res_add((short)(gModeW / 2), (short)(gModeH / 2));
    for (i = 0; i < NSTDRES; i++)
        if (kStdRes[i].w <= capW && kStdRes[i].h <= capH)
            res_add(kStdRes[i].w, kStdRes[i].h);
    res_add(capW, capH);                        /* native (fb-capped) */
}

int uno_pc64_res_count(void)
{
    build_res_list();
    return gResN;
}

void uno_pc64_res_get(int idx, short *w, short *h, short *zoom, Boolean *active)
{
    if (idx < 0 || idx >= gResN) { *w = *h = *zoom = 0; *active = 0; return; }
    *w = gResList[idx].w;
    *h = gResList[idx].h;
    *zoom = 0;                       /* fractional fill: no integer zoom label */
    *active = (Boolean)(uno_fb_w == *w && uno_fb_h == *h);
}

void uno_pc64_res_set(int idx)
{
    short w, h;
    if (idx < 0 || idx >= gResN) return;
    w = gResList[idx].w; h = gResList[idx].h;
    if (uno_fb_w == w && uno_fb_h == h) return;  /* already active */
    apply_desktop(w, h);
    uno_screen_changed();           /* core: new gScreen + full repaint */
}

/* Runner3D (and any full-screen 3D) renders far fewer pixels at a low fb
   resolution; the fractional fill-scaler then upscales it to the panel. */
static int gSavedW, gSavedH;
void uno_pc64_lowres(int on)
{
#ifdef UNO_PORT_HAS_3D
    int UNO_PORT_HAS_3D(void);
    /* The port's GPU draws the 3D (q8b): a smaller picture would only look worse. */
    if (on && UNO_PORT_HAS_3D()) return;
#endif
    if (on && !gLowres) {
        gSavedW = uno_fb_w; gSavedH = uno_fb_h; gLowres = 1;
        apply_desktop((int)(gModeW / 4), (int)(gModeH / 4));  /* ~1/16 the pixels */
        uno_screen_changed();
    } else if (!on && gLowres) {
        gLowres = 0;
        apply_desktop(gSavedW, gSavedH);
        uno_screen_changed();
    }
}

/* Ctrl+F10: cycle GOP modes (external monitors; a laptop panel may not sync a
   non-native mode - keep pressing it, the cycle returns to the native one).
   Plain F10 belongs to the focused app's menu bar. */
static void cycle_mode(void)
{
    UINT32 next;
    if (gDetached) return;          /* GOP SetMode died with boot services */
    next = (gGop->Mode->Mode + 1) % gGop->Mode->MaxMode;
    gGop->SetMode(gGop, next);
    set_geometry(-1);               /* re-derive; default zoom for the mode */
    uno_screen_changed();
}

/* ===========================================================================
 * driver connect + protocol discovery
 * ======================================================================== */
static void connect_all(void)
{
    UINTN n = 0, i;
    EFI_HANDLE *hs = 0;
    if (EFI_ERROR(gBS->LocateHandleBuffer(EFI_LOCATE_ALL_HANDLES, 0, 0, &n, &hs)))
        return;
    for (i = 0; i < n; i++) gBS->ConnectController(hs[i], 0, 0, 1);
    gBS->FreePool(hs);
}

/* Detach the firmware's own driver from a PCI device (bus/dev/fn) so a native
 * driver can take it over without the firmware fighting it. Needed for xHCI:
 * the firmware's USB stack keeps touching the controller otherwise, causing
 * intermittent HC errors when our driver reprograms it.
 *
 * Post-detach this is both impossible and pointless - DisconnectController is
 * a BOOT service, so calling it after ExitBootServices jumps into freed memory
 * (#UD at a stale address, which is exactly how it announced itself), and
 * there is no firmware driver left to disconnect. Report "nothing to do". */
typedef struct _EFI_PCI_IO_PROTOCOL {
    void *pad[14];                                 /* PollMem..Flush (14 members) */
    EFI_STATUS (*GetLocation)(struct _EFI_PCI_IO_PROTOCOL *,
                              UINTN *seg, UINTN *bus, UINTN *dev, UINTN *fn);
} EFI_PCI_IO_PROTOCOL;

int uno_pc64_pci_disconnect(int bus, int dev, int fn)
{
    static EFI_GUID pio = { 0x4cf5b200, 0x68b8, 0x4ca5,
        { 0x9e, 0xec, 0xb2, 0x3e, 0x3f, 0x50, 0x02, 0x9a } };
    EFI_STATUS (*disc)(EFI_HANDLE, EFI_HANDLE, EFI_HANDLE);
    UINTN n = 0, i; EFI_HANDLE *hs = 0; int done = 0;
    if (gDetached || !gBS) return 0;
    disc = (EFI_STATUS (*)(EFI_HANDLE, EFI_HANDLE, EFI_HANDLE))gBS->DisconnectController;
    if (EFI_ERROR(gBS->LocateHandleBuffer(EFI_LOCATE_BY_PROTOCOL, &pio, 0, &n, &hs)))
        return 0;
    for (i = 0; i < n; i++) {
        EFI_PCI_IO_PROTOCOL *p; UINTN s, b, d, f;
        if (EFI_ERROR(gBS->HandleProtocol(hs[i], &pio, (void **)&p))) continue;
        if (EFI_ERROR(p->GetLocation(p, &s, &b, &d, &f))) continue;
        if ((int)b == bus && (int)d == dev && (int)f == fn) { if (!EFI_ERROR(disc(hs[i], 0, 0))) done++; }
    }
    gBS->FreePool(hs);
    return done;
}

/* collect every instance of a pointer protocol (device handles first, the
   ConIn splitter aggregate last, so real hardware wins) */
static int collect(EFI_GUID *guid, void **out, int max)
{
    UINTN n = 0, i;
    EFI_HANDLE *hs = 0;
    void *p, *splitter = 0;
    int cnt = 0;
    if (EFI_ERROR(gBS->LocateHandleBuffer(EFI_LOCATE_BY_PROTOCOL, guid, 0, &n, &hs)))
        return 0;
    for (i = 0; i < n && cnt < max; i++) {
        if (EFI_ERROR(gBS->HandleProtocol(hs[i], guid, &p))) continue;
        if (hs[i] == gST->ConsoleInHandle) { splitter = p; continue; }
        out[cnt++] = p;
    }
    /* the splitter AGGREGATES the device instances - polling it alongside
       them applies every movement twice (the X1 Carbon's "jerky TrackPoint").
       It is only a fallback for firmware that publishes no device handles. */
    if (cnt == 0 && splitter) out[cnt++] = splitter;
    gBS->FreePool(hs);
    return cnt;
}

/* ===========================================================================
 * uno_pc64_init
 * ======================================================================== */
/* ===========================================================================
 * M3 - the firmware detach.  When the native stack covers this machine
 * (linear framebuffer + i8042 input + a FAT volume on the AHCI controller +
 * a calibrated TSC), call ExitBootServices and run on our own drivers:
 * native AHCI moves sectors, PS/2 supplies input, the TSC paces frames, the
 * CMOS RTC tells time.  Machines the native stack cannot cover (USB-only
 * boot media, no i8042 - e.g. the Surface) simply stay attached; every
 * service routes through the firmware exactly as before.
 * ======================================================================== */
static unsigned char gMMap[65536];      /* memory-map scratch for the EBS key */

/* A native KEYBOARD that survives ExitBootServices must cover this machine, or
 * a detached system is unusable (the shell is keyboard-driven and firmware
 * ConIn dies with EBS). That's the i8042 (PS/2), a bound I2C-HID keyboard, a
 * bound USB HID keyboard - or one we can PROVE we will bind at detach.
 *
 * That last arm is not a nicety. USB HID is a detached-mode source by
 * construction: xhci.c refuses the controller until the firmware is gone, so
 * uno_usb_hid_kbd_present() is necessarily 0 while this gate runs. Without a
 * prediction, a machine whose only keyboard is USB could never satisfy the
 * gate and could never detach - we would not leave the firmware until the
 * keyboard existed, and the keyboard could not exist until we left. That is
 * every desktop with USB-only input, including the ZimaBlade this programme
 * tests on (metal, 2026-07-29: `detached: 0`, ps2 kbd=0, i2c-hid present=0,
 * usb-hid kbd=0 - refused here, with a USB keyboard plugged in).
 *
 * uno_usbboot_hid_kbd() answers it the same way the boot volume is answered:
 * from the firmware's own descriptors, for a device the native stack will
 * actually be able to reach. A native pointer is a bonus, not required. */
static int native_kbd_for_detach(void) { return uno_dg_kbd_survives(); }

/* ...and a native POINTER must too, if the firmware is currently providing
 * one. This used to be waved through as "a bonus, not required", which is
 * true right up until it isn't: on a ThinkPad X1 Carbon the touchpad is an
 * I2C-HID device that may not bind, the TrackPoint arrives over firmware
 * SimplePointer, and USB HID is not in the shipping build. Detach then sets
 * gNAbs = gNPtr = 0 and the only working pointer on the machine disappears -
 * keyboard fine, mouse gone, no way back short of a reinstall.
 *
 * So: if the firmware has a live pointer and nothing native would replace it,
 * stay attached. A machine with no pointer either way still detaches (nothing
 * to lose), and one with a native pointer detaches as before.
 *
 * The i8042 aux port counts only when its self-test passes - a bare
 * uno_ps2_present() says the CONTROLLER answers, which on a laptop is the
 * keyboard's EC and says nothing about whether a mouse is attached.
 *
 * PHASE B (docs/DETACH-COMPLETION-PLAN.md): both gates moved into
 * detachgate.c, which decides them from the firmware's own DEVICE PATHS
 * instead of from a shape argument about the machine. What went away:
 *
 *  - the pointer gate used to count LPSS I2C controllers as a proxy for
 *    "modern laptop whose pointer lives on I2C", and so refused the X1 Carbon
 *    whenever its I2C-HID pad failed to bind - even though that machine's
 *    OTHER pointer, the TrackPoint, is a PS/2 Elan on the aux port that
 *    uno_ps2_init() claims at detach anyway. The proxy could not see it: the
 *    aux port cannot be self-tested while the firmware owns the i8042. The
 *    firmware's own descriptor says it outright, publishing that pointer as a
 *    PNP0Fxx device, and reading a descriptor touches no hardware at all.
 *
 *  - the keyboard gate keeps every arm it had, including usbboot's prediction
 *    for USB-only machines (without which a USB-keyboard desktop could never
 *    satisfy it: the keyboard cannot exist until we detach, and we would not
 *    detach until the keyboard existed).
 *
 * Naming the BLOCKING DEVICE is phase D of the same plan: a glance at the
 * System window should say which part of the machine is holding it attached,
 * not merely that something is. */
static void detach_blame(unsigned char cls, unsigned char sub)
{
    uno_dg_set_blocker(uno_dg_dev_str(cls, sub));
}

/* The boot PARTITION's device path (LoadedImage->DeviceHandle), or NULL.  The
 * storage safety gate (blkdev is_boot / unostorage) prefix-matches a whole-disk
 * path against this to refuse wiping the disk UnoDOS booted from. */
void *uno_pc64_boot_dp(void)
{
    static EFI_GUID li_guid = { 0x5b1b31a1, 0x9562, 0x11d2,
        { 0x8e, 0x3f, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };
    static EFI_GUID dp_guid = { 0x09576e91, 0x6d3f, 0x11d2,
        { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };
    typedef struct { UINT32 Revision; EFI_HANDLE ParentHandle;
                     void *SystemTable; EFI_HANDLE DeviceHandle; } LImin;
    LImin *li = 0; void *dp = 0;
    if (gDetached || !gBS) return 0;             /* fw paths die at detach */
    if (EFI_ERROR(gBS->HandleProtocol(gIH, &li_guid, (void **)&li)) || !li) return 0;
    if (EFI_ERROR(gBS->HandleProtocol(li->DeviceHandle, &dp_guid, &dp))) return 0;
    return dp;
}

/* DETACH.CFG - the operator's override, read off any mounted volume.
 *
 * Detach is irreversible and its gates are all inference; the escape hatch for
 * a machine the inference gets wrong is a file you can drop on the stick from
 * any other computer, with no rebuild. One word per line, first match wins:
 *
 *   off      never detach on this machine (equivalent to -DUNO_NO_DETACH)
 *   nousb    detach normally, but never on a USB-booted system (the pre-P4
 *            behaviour - the conservative setting while USB MSC is young)
 *   on       force the default (present so a file can say "yes, deliberately")
 *   nowrite  detach normally, then SKIP the post-detach telemetry writes.
 *            Diagnostic: those writes are the first native disk write a
 *            detached machine makes, and on a USB boot the first WRITE(10)
 *            the xHCI stack has ever issued - every access before them is a
 *            read. A machine that hangs without this word and boots with it
 *            has named the write path, in one boot and with no rebuild. It
 *            costs that boot's telemetry, which is the trade.
 */
static int cfg_word(const char *w)
{
    unsigned char buf[128];
    int v, n = uno_fs_volumes();
    for (v = 0; v < n; v++) {
        long got = uno_fs_read(v, "DETACH.CFG", buf, (long)sizeof buf - 1);
        long i;
        if (got < 0) continue;
        buf[got] = 0;
        for (i = 0; i < got; i++) {                 /* whitespace-separated */
            const char *p = w;
            long j = i;
            if (i && buf[i - 1] > ' ') continue;    /* mid-token            */
            while (*p && buf[j] == (unsigned char)*p) { p++; j++; }
            if (!*p && buf[j] <= ' ') return 1;
        }
        return 0;                                   /* file found, word absent */
    }
    return 0;
}

/* The heap's first step (docs/MAMMOTH-PORT-PLAN.md 4.9). malloc's arena was a
 * fixed 32 MB in .bss whatever the machine had, shared by the kernel and every
 * app. Before the firmware goes, give the heap a share of what the memory map
 * says is free: a quarter, at most 512 MiB, at least 16 MiB, halving on a
 * refusal, below 4 GiB (a driver may DMA into a malloc'd buffer). The other
 * three quarters stay for the module arena, an appliance's guest carve and the
 * firmware itself. A BIOS boot keeps the 32 MB: it has one bump allocator and
 * the module arena owns it (pc64_modload.c). */
static unsigned long long gHeapGrown;
unsigned long long uno_heap_grown(void) { return gHeapGrown; }
int uno_heap_add_region(void *base, unsigned long long bytes);
static void heap_reserve(void)
{
    typedef EFI_STATUS (*GMM_FN)(UINTN *, void *, UINTN *, UINTN *, UINT32 *);
    typedef EFI_STATUS (*AP_FN)(UINTN, UINTN, UINTN, unsigned long long *);
    UINTN sz = sizeof gMMap, key = 0, dsz = 0, i;
    UINT32 ver = 0;
    unsigned long long freeb = 0, want;
    if (!gBS || gHeapGrown) return;
    if (((GMM_FN)gBS->GetMemoryMap)(&sz, gMMap, &key, &dsz, &ver) != EFI_SUCCESS || !dsz) return;
    for (i = 0; i + dsz <= sz; i += dsz) {
        UINT32 type = *(UINT32 *)(gMMap + i);
        unsigned long long pages = *(unsigned long long *)(gMMap + i + 24);
        if (type == 7) freeb += pages << 12;          /* EfiConventionalMemory */
    }
    want = freeb / 4;
    if (want > (512ull << 20)) want = 512ull << 20;
    want &= ~0xFFFFFull;
    while (want >= (16ull << 20)) {
        unsigned long long mem = 0xFFFFFFFFull;       /* AllocateMaxAddress  */
        if (((AP_FN)gBS->AllocatePages)(1, 2 /* EfiLoaderData */, (UINTN)(want >> 12), &mem)
                == EFI_SUCCESS) {
            if (uno_heap_add_region((void *)mem, want)) gHeapGrown = want;
            uno_dbg_log("heap: +%llu MiB at 0x%llx (%llu MiB conventional free)",
                        want >> 20, mem, freeb >> 20);
            return;
        }
        want >>= 1;
    }
    uno_dbg_log("heap: no extra region (%llu MiB conventional free)", freeb >> 20);
}

static int try_detach(void)
{
    typedef EFI_STATUS (*GMM_FN)(UINTN *, void *, UINTN *, UINTN *, UINT32 *);
    typedef EFI_STATUS (*EBS_FN)(EFI_HANDLE, UINTN);
    int t, had_i8042;
/* EVERY LINE THIS FUNCTION LOGS GOES THROUGH uno_dbg_log, NOT dbg_puts.
 *
 * dbg_puts is `outb(0x402)` under -DUNO_DBGCON and an empty function
 * otherwise: QEMU's debug console, in a build nobody takes to a laptop, and
 * METAL-CHECKLIST says as much in as many words ("a -DUNO_DBGCON build is
 * silent here"). So the gate's whole diagnostic - the reading it took, the
 * keyboard it wanted, the volume it could not reclaim - existed only in the
 * emulator, on a decision whose entire difficulty is that it behaves
 * differently on every real machine.
 *
 * uno_dbg_log writes the kernel log AND the debugcon, so QEMU keeps exactly
 * what it had and metal gains the same lines in CRASH\<machine>\BOOTLOG.TXT.
 * Same correction as `62874dc8` made for the iwlwifi join diagnostic; the
 * comment below has claimed "this reaches the kernel log" since it was
 * written, and now it is true. Compiles away in production, as before. */
#define REFUSE(msg, block) do { gDetachWhy = (msg); gDetachBlocked = (block); \
                                uno_dbg_log("detach: %s", (msg)); return 0; } while (0)
    if (gDetached) return 1;
    /* Log what the gate SEES before logging what it decided. The ZimaBlade
     * rounds turned on exactly this: three sessions were spent inferring a
     * cause from what was missing, and the deadlock broke the moment the
     * machine reported per-port state directly. A refusal one line further
     * down is only diagnosable next to the reading it came from - and this
     * reaches the kernel log, which a killed guest still has, rather than the
     * env block, which only survives a clean power-off. */
    {   char dg[160];
        uno_dg_status_str(dg, (int)sizeof dg);
        uno_dbg_log("detach gate: %s", dg);
    }
    if (gUseBlt || !gVram)        REFUSE("no linear framebuffer", 0);
    if (!native_kbd_for_detach()) {
        const char *hw = ""; uno_usbboot_hid_status(0, 0, &hw);
        /* the keyboard we could not claim is on whichever bus the firmware is
         * reading it from: the xHCI for USB, an LPSS I2C controller otherwise */
        detach_blame(0x0C, uno_dg_fw_kbd_transport() == UNO_DGT_USB ? 0x03 : 0x80);
        gDetachWhy = hw; gDetachBlocked = 1;   /* say WHICH keyboard we wanted */
        uno_dbg_log("detach: no native keyboard - %s", hw);
        return 0;
    }
    /* refuse to trade a working firmware pointer for no pointer at all */
    if (uno_dg_would_strand_pointer()) {
        detach_blame(0x0C, uno_dg_fw_ptr_transport() == UNO_DGT_USB ? 0x03 : 0x80);
        REFUSE("would lose the only pointer", 1);
    }
    if (!uno_native_tsc_ok())     REFUSE("no TSC time base", 0);
    (void)uno_fs_volumes();     /* force the native FAT mount (fw transport) */
    if (cfg_word("off"))          REFUSE("DETACH.CFG says off", 1);
    /* Latch `nowrite` HERE, while the firmware can still read the file. It
     * suppresses the post-detach telemetry writes, which on a USB boot are the
     * FIRST WRITE(10) the native stack ever issues - so a machine that hangs
     * with it set and completes with it clear has told you the write path is
     * the problem, in one boot and without a rebuild. Reading it after detach
     * would depend on the very stack under suspicion. */
    gNoWrite = cfg_word("nowrite");
    /* F8: "some volume survives" is not enough - the volume we BOOTED from
     * must survive.  A USB boot volume outlives detach only when the native
     * USB mass-storage path can reclaim it: usbmsc.c over xhci.c, and only on
     * the exact device shape usbboot's preflight confirmed. */
    if (uno_usbboot_is_usb()) {
        const char *why = "";
        uno_usbboot_status(0, 0, 0, &why);
        if (cfg_word("nousb")) REFUSE("DETACH.CFG says nousb", 1);
        if (!uno_usbboot_native_ok()) {
            detach_blame(0x0C, 0x03);           /* the USB host controller */
            gDetachWhy = why; gDetachBlocked = 1;
            uno_dbg_log("detach: USB boot volume would be stranded - %s", why);
            return 0;
        }
        /* A USB boot detaches by DEFAULT as of 2026-07-30, confirmed on metal:
         * the ZimaBlade runs with no firmware, storage and network and keyboard
         * and mouse all native, with every USB device behind a hub because that
         * box has a single port. Getting there took SuperSpeed burst sizing and
         * endpoint recovery, real-time deadlines, hub enumeration, multi-TT
         * programming and the full-speed EP0 max packet - see pc64/USB.md.
         *
         * What has NOT changed is the shape of the risk: the preflight proves
         * the stick is the right SHAPE, never that sustained reads will work,
         * because proving that means driving the device and driving it means
         * taking the controller, which is the irreversible step itself. Past
         * ExitBootServices there is no way back. `DETACH.CFG: nousb` is the
         * escape hatch for a machine this gets wrong, and it needs no rebuild -
         * drop the file on the stick from any other computer. */
        uno_dbg_log("detach: USB boot volume is reclaimable - %s", why);
    }
    if (!uno_fat_native_eligible()) {
        /* Log the working, not just the verdict. This refusal is the one that
         * stands between the Surface and a detached machine, and on its own it
         * cannot tell you whether the eMMC controller is missing from PCI,
         * present but not where the system lives, or simply has no driver.
         * uno_fat_native_status() reads that out of PCI config space without
         * touching anything - and it reaches the kernel log, which a killed
         * guest still has, rather than the env block, which needs a clean
         * power-off. Same reasoning as the `detach gate:` line above. */
        char st[160];
        uno_fat_native_status(st, (int)sizeof st);
        uno_dbg_log("detach storage: %s", st);
        REFUSE("no native-reachable volume carries the system", 0);
    }
#undef REFUSE
    had_i8042 = uno_ps2_present();
    uno_fat_sync();             /* flush write-back lines while fw Block IO lives */
    { void uno_modload_reserve(void); uno_modload_reserve(); }
                                /* executable arena for post-detach .UNO loads */
    uno_vmm_reserve();          /* ...and the guest carve, for the same reason:
                                   AllocatePages does not exist on the far side
                                   of the door. Inert on a machine that cannot
                                   host an appliance. */
    { void uno_iwl_reserve(void); uno_iwl_reserve(); }
                                /* ...and the Intel WiFi DMA arena, for the same
                                   reason AGAIN - and this one is not about
                                   running out of memory but about WHERE it is.
                                   The driver's fallback arena is .bss, and a
                                   firmware that loads us above 4 GB (the
                                   Surface: image_base 0x140000000) puts .bss
                                   somewhere the device cannot address. The card
                                   then comes up perfectly and receives nothing.
                                   Inert when there is no Intel WiFi. */
    for (t = 0; t < 2; t++) {   /* per spec: one retry after a fresh map */
        UINTN sz = sizeof gMMap, key = 0, dsz = 0;
        UINT32 ver = 0;
        if (((GMM_FN)gBS->GetMemoryMap)(&sz, gMMap, &key, &dsz, &ver) != EFI_SUCCESS)
            break;
        if (((EBS_FN)gBS->ExitBootServices)(gIH, key) == EFI_SUCCESS) {
            gDetached = 1;
            gBltFast = 0;                     /* Blt needs boot services       */
            gKeyEx = 0; gNAbs = gNPtr = 0;    /* firmware input died with EBS  */
            if (had_i8042) uno_ps2_init();    /* the i8042 is ours now         */
#ifdef UNO_DEBUG
            /* ARM THE FAULT REPORTER AND THE WATCHDOG HERE, NOT AFTER
             * try_detach() RETURNS.
             *
             * Everything below this line - SDHCI/NVMe/AHCI bring-up, the xHCI
             * takeover, usbmsc's bind, the FAT remount, usbhid's claim - used
             * to run in a window with NO IDT OF OURS AND NO WATCHDOG. The
             * firmware's IDT is still loaded and its handlers are in memory we
             * just took back, so a fault there triple-faults the machine with
             * no report and no output, and a spin sits forever: exactly the
             * three silent Surface Laptop Go boots this was written for.
             *
             * Nothing here needs boot services. uno_dbg_on_detach() wants the
             * TSC (calibrated at the top of uno_pc64_init) and the LAPIC, both
             * already ours. It invalidates the cached crash volume on the way
             * in, which is correct: the remount below is what re-finds it, and
             * nothing writes to disk in between - uno_dbg_log goes to the RAM
             * stash, which is the whole point, because that stash survives a
             * warm reset and the watchdog's reset IS a warm one.
             *
             * The 120 s grace before the watchdog enforces its 20 s stall rule
             * is longer than any healthy takeover, so a machine that hangs in
             * here now resets ITSELF and reports on the next boot. */
            uno_dbg_on_detach();
            gDbgArmedEarly = 1;
            uno_dbg_log("detached: IDT + LAPIC watchdog armed BEFORE the "
                        "storage/USB takeover - anything below this line is "
                        "now reportable");
#endif
            /* STORAGE FIRST.  On a USB boot the system volume only exists
             * again once usbmsc has claimed the stick (uno_blk_detach brings
             * it up), and everything downstream - module loads, telemetry,
             * the shell's own files - depends on it.  Input can wait a few
             * milliseconds; the boot volume cannot. */
            uno_blk_detach();                 /* native AHCI/NVMe/SDHCI/MSC    */
            uno_fat_remount();                /* same disks, native transport  */
            uno_fs_remap();
            /* the volume NUMBERING just changed: unolog caches the volume
             * holding \LOGS, and a stale index there does not miss - it
             * addresses a different disk. Same lesson the crash volume
             * learned on 2026-07-31. */
            unolog_storage_remapped();
            /* A USB stick is not ready the instant its endpoints are
             * configured - it has just been handed to a different host driver
             * mid-life, and the first READ(10) after that can come back short
             * while the device settles. The mount is a one-shot: if it reads
             * nothing it caches an empty volume set and the system volume is
             * gone for good. So give it a few more goes before believing it. */
            for (t = 0; t < 3 && !uno_fat_native_eligible(); t++) {
                uno_pc64_delay_ms(100);
                uno_fat_remount();
                uno_fs_remap();
            }
            /* I2C-HID kbd/pad were already native (polled the same either way).
             * USB HID: firmware no longer owns xHCI, so claim external USB
             * keyboards/mice now (harmless no-op if none / already up). */
            uno_usb_hid_init();
            /* Did the system volume actually come back?  Every gate above is
             * inference about hardware we could not touch while the firmware
             * held it, so the one authoritative check is possible only here,
             * on the far side of the door.  There is no way back - but a
             * machine that says WHY it is broken beats one that just is. */
            /* ON A USB BOOT, ONLY usbmsc CAN ANSWER THIS.
             *
             * uno_fat_native_eligible() asks a generic question - is there a
             * natively-reachable volume carrying \EFI\BOOT\BOOTX64.EFI - and
             * ANY other operating system's ESP answers yes, because that is
             * the removable-media fallback path every UEFI OS installs to and
             * a Windows Boot Manager has an MZ header like everything else.
             *
             * On the Surface Laptop Go that is not hypothetical. The native
             * stack opened the wrong xHCI, the boot stick never came back,
             * SDHCI brought up the INTERNAL eMMC instead, its Windows ESP
             * satisfied the test, and the machine sailed past this check and
             * wrote its telemetry onto another OS's boot partition - through
             * an SDHCI driver that had never run on real hardware. It hung
             * mid-write and left that machine unable to boot anything.
             *
             * So: if we booted from USB, the system volume is back only if
             * the BOOT DEVICE is back. Nothing else counts, and being wrong
             * here costs a disk that was never ours to touch. */
            if (!uno_fat_native_eligible() ||
                (uno_usbboot_is_usb() && !uno_usbmsc_boot_bound())) {
                gDetachStranded = 1;
                gDetachWhy = uno_usbboot_is_usb() ? uno_usbmsc_why()
                                                  : "system volume did not return";
                /* AND WRITE NOTHING. A stranded machine has no volume of ours
                 * to write to; every write from here would land on a stranger's
                 * disk. The RAM stash still carries the whole account to the
                 * next boot, which is where it belongs. */
                gNoWrite = 1;
                /* SAY SO ON THE SCREEN. A stranded machine has no storage to
                 * log to and, if its input was USB, no way to be asked - it
                 * just sits there looking dead, which is exactly how the
                 * ZimaBlade spent an afternoon on 2026-07-29. The framebuffer
                 * is hardware we still own, so use it: the operator needs to
                 * know this is a known state with a known way out, not a brick. */
                splash_step(100, "detach failed - power off and remove the USB stick");
                uno_dbg_log("DETACHED BUT STRANDED: the system volume did not "
                            "come back on native drivers - usbmsc: %s",
                            uno_usbmsc_why());
            } else {
                /* The pointer gate is a prediction too, and the same argument
                 * applies to it: check on this side of the door and SAY so.
                 * Unlike the boot volume this is not fatal - the shell is
                 * keyboard-driven - so it colours the System window rather
                 * than declaring the machine stranded. */
                const char *pwhy = "";
                gDetachWhy = uno_dg_ptr_arrived(&pwhy) ? "running on our own drivers"
                                                       : pwhy;
                if (pwhy[0]) uno_dbg_log("detach: %s", pwhy);
            }
            uno_dbg_log("detached: ExitBootServices done - native storage/input/timers");
            return 1;
        }
    }
    gDetachWhy = "ExitBootServices refused";
    uno_dbg_log("detach: ExitBootServices failed - staying attached");
    return 0;
}

void uno_pc64_init(void)
{
    static EFI_GUID gopGuid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
    static EFI_GUID ptrGuid = EFI_SIMPLE_POINTER_PROTOCOL_GUID;
    static EFI_GUID absGuid = EFI_ABSOLUTE_POINTER_PROTOCOL_GUID;
    int i;

    /* TSC time base FIRST (phase C). It used to be calibrated near the end of
     * init, which left every delay before that point - the splash, the bring-up
     * stripes, the startup chime - riding firmware Stall for no reason. It only
     * ever needed gBS, which we have had since efi_main, so doing it here makes
     * uno_pc64_delay_ms native for the whole of the rest of the boot and leaves
     * exactly one firmware Stall in the system: this one. */
    if (gBI) {
        /* No Stall to calibrate against, and CPUID's TSC-frequency leaf does
         * not exist before Skylake - which is most of what this path targets.
         * PIT channel 2 is the method that has worked since the 8253. */
        unsigned long long per_us = uno_bios_calibrate_tsc();
        uno_native_tsc_set(per_us ? per_us : 1000);
    } else {
        unsigned long long t0 = uno_native_rdtsc();
        gBS->Stall(50000);
        uno_native_tsc_set((uno_native_rdtsc() - t0) / 50000);
    }

    if (!gBI && (EFI_ERROR(gBS->LocateProtocol(&gopGuid, 0, (void **)&gGop)) || !gGop)) {
        con_puts("pc64: no GOP - cannot continue\r\n");
        for (;;) CPU_HALT();
    }

    set_geometry(-1);               /* keep the native mode, auto zoom */
    choose_present_path();          /* direct stores vs Blt: measure, take the
                                       winner (the fb is uncached on every
                                       machine tested, so this is the frame) */
    splash_step(1, "graphics (GOP + geometry)");    /* the splash appears */

    /* Everything in this block asks the firmware to bind or hand over a device.
     * On a BIOS boot there is no firmware to ask and no protocol to collect, so
     * it is skipped whole rather than stubbed: the native drivers below are the
     * only input this machine will ever have, which is the same position a
     * detached UEFI machine reaches - just from the first instruction. */
    if (!gBI) {
        connect_all();
        splash_step(2, "connecting drivers");

        gNAbs = collect(&absGuid, (void **)gAbs, MAXPTR);
        gNPtr = collect(&ptrGuid, (void **)gPtr, MAXPTR);
        for (i = 0; i < gNAbs; i++) gAbs[i]->Reset(gAbs[i], 0);
        for (i = 0; i < gNPtr; i++) gPtr[i]->Reset(gPtr[i], 0);
        /* NB: the firmware KEYBOARD is deliberately not touched here - see the
         * block after uno_i2c_hid_init() below for why the order matters. */
    } else {
        splash_step(2, "native drivers");
        uno_ps2_init();             /* the i8042 is ours from the start here */
    }
    splash_step(3, "input (pointer + keyboard)");
    splash_stage(3, "trackpad (I2C-HID)");
    uno_dbg_check("init:i2c-hid");
    uno_i2c_hid_init();             /* native trackpad + keyboard; inert unless built in */

    /* THE FIRMWARE KEYBOARD IS THE FALLBACK, SO ASK FOR IT LAST.
     *
     * poll_keyboard() has always refused to read firmware ConIn once a native
     * keyboard is bound, and the comment above native_kbd_present() says why:
     * on a touch machine, ConIn being consumed is what keeps the firmware's
     * on-screen keyboard drawn. But this handshake - Reset(ConIn), open
     * SimpleTextInputEx, and SetState(KEY_STATE_EXPOSED), which is an explicit
     * "this application wants keystrokes with their modifier state" - ran
     * unconditionally, and it ran BEFORE uno_i2c_hid_init() had a chance to
     * bind anything. So on the Surface, whose keyboard is I2C-HID, the
     * firmware was asked for text input at every boot and only told to stop
     * afterwards, which is not the same thing as never asking.
     *
     * Moved below the native probe and skipped outright when that probe found
     * a keyboard. A machine with no native keyboard is unaffected: it takes
     * the identical path a few lines later than it used to.
     *
     * What is skipped is only the two calls that ASK: Reset(ConIn) and
     * SetState. The protocol handle itself is still looked up, because
     * HandleProtocol is a passive query that requests nothing, and holding it
     * keeps the firmware path available as a fallback if the native keyboard
     * ever turns out to bind without delivering (which is precisely the
     * Surface's open checklist item). Nothing is taken away that the machine
     * might need to type on.
     *
     * This is the half of the OSK question that costs nothing to get right.
     * It is NOT a claim that it removes the icon - firmware that draws it from
     * the mere presence of a touch digitiser will keep drawing it, and the
     * only guaranteed removal remains a real detach (pc64/DETACH.md), which on
     * this machine waits on native eMMC. Metal is the only test. */
    if (!gBI) {
        static EFI_GUID exGuid = EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL_GUID;
        int native_kbd = uno_i2c_hid_kbd_present();
        if (EFI_ERROR(gBS->HandleProtocol(gST->ConsoleInHandle, &exGuid,
                                          (void **)&gKeyEx)))
            gKeyEx = 0;
        if (!native_kbd) {
            if (gST->ConIn) gST->ConIn->Reset(gST->ConIn, 0);
            /* Ask for PARTIAL keystrokes (UEFI's "key state exposed"). They
             * carry no character, so the key stream ignores them - but they
             * are the only report a modifier going UP ever generates, and
             * without them Alt-held/Alt-released is indistinguishable while
             * attached. Best-effort: firmware that refuses simply keeps the
             * pre-existing behaviour, and the poll drain is budgeted, so
             * firmware that over-reports cannot spin the loop. */
            if (gKeyEx && gKeyEx->SetState) {
                typedef EFI_STATUS (*SETST_FN)(EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL *,
                                               UINT8 *);
                UINT8 ts = EFI_TOGGLE_STATE_VALID | EFI_KEY_STATE_EXPOSED;
                ((SETST_FN)gKeyEx->SetState)(gKeyEx, &ts);
            }
        }
    }
#ifdef UNO_USBHID_TEST
    /* eager native USB HID (test only): takes xHCI from the firmware while
     * attached so QEMU can exercise it with -device usb-kbd/usb-mouse. In
     * production USB HID comes up at detach (post-ExitBootServices) instead. */
    uno_usb_hid_init();
#endif
    splash_stage(3, "storage (AHCI / NVMe / FAT)");
    uno_dbg_check("init:storage");
    uno_fat_init();                 /* native block + FAT stack (AHCI + fw sectors) */
    uno_dbg_boot_marker();          /* EARLIEST possible proof-of-boot: storage
                                       is up, so record that this kernel ran
                                       before anything later can fail silently */
    uno_dbg_flush_residue();        /* debug build: persist any crash/hang report
                                       the PREVIOUS boot left in the RAM stash */
    /* unodevices: enumerate, bind the built-in drivers, then let \DRIVERS\
     * have its turn (phases 2 and 4). Here rather than earlier because
     * devmgr_load_drivers() reads files, so the FAT stack above has to exist.
     *
     * Binding is cheap and touches no hardware: every built-in probe either
     * records its device or declines. The storage probes decline on purpose
     * while the firmware still owns their controllers; uno_blk_detach() gives
     * them the pass where they can accept. */
    devmgr_bind_all();
    devmgr_load_drivers();
#ifdef UNO_STORTEST
    uno_fat_selftest();             /* WRTEST.REQ -> WRTEST.OK (harness write proof) */
#endif
#ifdef UNO_ACPI
    /* Bring up the AML interpreter (unoacpi): parse the firmware's DSDT/SSDTs
     * and locate the battery/lid devices.  Read-only (NO_ACPI_MODE, no SCI/GPE)
     * and every EC/SMBus wait is TSC-bounded, so a hostile or absent EC times
     * out instead of hanging; on QEMU (no battery) this is a clean no-find. */
    splash_stage(3, "power (ACPI / AML)");
    uno_dbg_check("init:acpi");
    if (gBI) {
        /* The BIOS path supplies the three things boot services used to: the
         * RSDP by scanning the EBDA and ROM area, an 8 MB arena from the E820
         * map, and a clock from the TSC calibrated above. A machine with no
         * usable run that large simply gets no ACPI, which costs battery
         * percentage and lid state and nothing else. */
        unsigned long long arena = uno_bios_find_ram(gBI, UNO_ACPI_ARENA_BYTES);
        if (arena)
            uno_acpi_start_bios(uno_bios_find_rsdp(),
                                (void *)(unsigned long long)arena,
                                UNO_ACPI_ARENA_BYTES);
    } else {
        uno_acpi_start(gST);
    }
    /* F4: now that the namespace is up, re-probe I2C-HID with the REAL slave
     * address + descriptor register from PNP0C50 _CRS/_DSM. The blind PCI
     * grid bound nothing on any tested machine; this is the targeted pass. */
    uno_i2c_hid_acpi_retry();
#endif
    splash_stage(3, "audio (HD Audio / AC'97)");
    uno_dbg_check("init:audio");
    uno_snd_init();                 /* PCM audio: HD Audio / AC'97 if present */
    { void unoamp_out_init(void); unoamp_out_init(); }
    { void unoamp_in_init(void);  unoamp_in_init();  }
    { void unoamp_mod_init(void); unoamp_mod_init(); }
    { void unoamp_vis_init(void); unoamp_vis_init(); }
    { void unoamp_dsp_init(void); unoamp_dsp_init(); }
    { void unoamp_enc_init(void); unoamp_enc_init(); }
                                    /* UnoAmp: register the built-in sinks and
                                       pick one, now that the probe has run */
    { void unolog_init(void); unolog_init(); }
                                    /* system log: after uno_fat_init so \LOGS
                                       is reachable on the first record. It is
                                       safe earlier - records buffer until a
                                       volume appears - but starting it here
                                       means the config is read before anything
                                       has been filtered by the default. */
    splash_stage(3, 0);
    dbg_puts(uno_snd_active() ? "snd: pcm device up\n" : "snd: pc speaker\n");
    splash_step(4, "starting up");  /* ready - the bar fills, core takes over */
    /* Past this point there is no bar left to fill, but the WHITE loading text
     * keeps naming each stage. These stages touch real silicon (speaker, timer,
     * storage writes, the detach handoff) and on some firmware (the MacBook
     * hangs here with the bar full and NO telemetry - Apple firmware, our FAT
     * never reaches the USB stick, and debugcon is SMM-trapped on the laptops)
     * the SCREEN is the only channel that can say where it wedged. */
    splash_stage(4, "startup chime");
    uno_pc64_chime();               /* startup chime: loading complete */

    dbg_puts("unodos-pc64: init done\n");

    /* unovirt A0: read the virtualization capabilities while boot services are
     * still alive.  It must happen HERE rather than lazily, because the RAM
     * figure comes from the firmware's memory map and that map dies at
     * ExitBootServices, taking with it the one input the carve size depends
     * on.  The probe writes nothing and cannot fault; see pc64/UNOVIRT.md. */
    (void)uno_vmm_probe();

    splash_stage(4, "saving boot log");
    uno_dbg_check("init:detach");
#ifdef UNO_DEBUG
    /* Capture telemetry BEFORE the detach attempt.
     *
     * Detach can STRAND a USB-booted system: the native stack has AHCI/NVMe/
     * SDHCI but no USB mass-storage driver, so once boot services are gone the
     * boot stick is unreachable and NOTHING can be written - which is exactly
     * what happened on the Latitude (instrumented build booted, zero telemetry
     * on the stick). Writing here means every machine leaves its boot log and
     * env block even if the detach that follows loses the volume. */
    uno_dbg_envblock();
    /* Name every USB host controller while the firmware still owns them all.
     * Config space only - no BAR touched, nothing disconnected - so it is safe
     * here, and here is the only place it is USEFUL: on a machine that hangs
     * after detaching, this copy of the log is the one that reaches the disk.
     * It also settles which controller find_xhci() will pick, which on an Ice
     * Lake part with a second (Thunderbolt) xHCI is not obvious. */
    uno_xhci_inventory_log();
    uno_dbg_log("pre-detach: volumes=%d - writing telemetry now, because a "
                "detach that strands a USB boot volume would silence it",
                uno_fs_volumes());
    uno_dbg_write_bootenv();
    uno_dbg_write_bootlog();
#endif
#ifdef UNO_ATTACHED_HEAP
    heap_reserve();                     /* a port that never detaches (q8b/)  */
#endif
#ifndef UNO_NO_DETACH
    /* A BIOS boot has nothing to detach FROM. Saying so explicitly matters:
     * gDetachWhy is what the System window renders, and "not evaluated" on a
     * machine that is running entirely on its own drivers would be a lie of
     * exactly the kind the detach programme spent months removing. */
    if (gBI) {
        gDetachWhy = "BIOS boot: native from reset";
        /* try_detach() reserves the module arena on its way out of the
         * firmware. This path never calls it, and an unreserved arena means
         * NO loadable app can start - a failure that leaves the desktop
         * looking perfectly healthy. */
        { void uno_modload_reserve(void); uno_modload_reserve(); }
    } else {
        heap_reserve();             /* while AllocatePages still exists */
        splash_stage(4, "detaching from firmware");
        try_detach();               /* M3: leave the firmware behind if the
                                       native stack covers this machine */
    }
#endif
    /* THE TAKEOVER, ON THE SCREEN.
     *
     * A machine that has just detached from a USB boot may have no volume to
     * log to and no way to be asked a question. The framebuffer is hardware we
     * still own and it is the ONLY channel that always works here - the same
     * argument the stranded path already makes one screen up, applied to the
     * case where the takeover SUCCEEDED and something after it did not.
     *
     * On the Surface Laptop Go three consecutive boots reached this exact
     * point and stopped, and not one of them could say whether the controller
     * had come up, how many devices it found, or whether the stick was back. */
    if (gDetached) {
        static char tv[128];         /* static: the splash redraws from it */
        uno_usb_takeover_str(tv, (int)sizeof tv);
        g_splash_note = tv;          /* STICKY - every later step redraws it */
        splash_stage(4, "usb takeover");
        uno_dbg_log("takeover: %s", tv);
    }
    splash_stage(4, "starting desktop");

#ifdef UNO_DEBUG
    /* debug build: the environment block wants the FINAL machine state
     * (post-detach), then arm the freeze watchdog - the LAPIC timer once
     * detached, a firmware timer event otherwise.
     *
     * EVERY STEP FROM HERE NAMES ITSELF ON THE SPLASH. This window is where
     * the Surface hangs, and "starting desktop" covered all of it: the env
     * block, the watchdog, the hypervisor self-test, the first native disk
     * write and the security bring-up were one indistinguishable line. A
     * frozen splash should say which of them it froze in. */
    splash_stage(4, "dbg: env block");
    uno_dbg_envblock();                 /* re-read: detach changes the picture */
    splash_stage(4, "dbg: watchdog");
    /* ...unless try_detach already armed it, which it does on a detached
     * machine so the takeover itself runs under the reporter. Re-arming would
     * re-calibrate the LAPIC and restart the heartbeat grace for no gain. */
    if (gDetached) { if (!gDbgArmedEarly) uno_dbg_on_detach(); }
    else           uno_dbg_watchdog_start();
    /* unovirt A1, and the position is load-bearing in BOTH directions.
     *
     * Not earlier than detach: the appliance gate requires a detached machine
     * (our own IDT, our own LAPIC, a memory map nothing else rewrites), so a
     * selftest run before it would only ever record "still attached".
     *
     * Not before uno_dbg_on_detach() either, which is where that IDT actually
     * gets installed. VMRUN can #GP or #UD for a dozen reasons, and in the
     * window between ExitBootServices and our own IDT there is nothing to
     * catch it: the fault triple-faults the machine with no report and no
     * output, which is exactly how this arrived. Behind the IDT the same
     * fault is a CR report naming the instruction. */
    splash_stage(4, "dbg: hypervisor self-test");
    uno_vmm_selftest();
    uno_dbg_envblock();                 /* ...and again: the selftest's verdict
                                           is part of the picture, and it does
                                           not exist until the line above ran */
    uno_dbg_check("init:done");
    /* Second pass, best-effort. If detach stranded us this writes nothing and
     * the PRE-detach copy above is what survives - which is the whole point of
     * writing twice. A vanished volume count here is itself the diagnosis. */
    uno_dbg_log("init done: detached=%d volumes=%d - shell starting "
                "(HUD + stress driver run from the shell's main loop)",
                gDetached, uno_fs_volumes());
    if (gDetached && uno_fs_volumes() <= 1)
        uno_dbg_log("WARNING: detached and no writable volume remains - this "
                    "system has lost its boot device; telemetry after this "
                    "point cannot be persisted");
    /* The first native disk WRITE on a detached machine, and on a USB boot the
     * first WRITE(10) the xHCI stack has ever issued - reads got us this far.
     * DETACH.CFG `nowrite` skips it so that suspicion can be tested. */
    if (gNoWrite) {
        splash_stage(4, "dbg: telemetry SKIPPED (DETACH.CFG nowrite)");
        uno_dbg_log("nowrite: post-detach telemetry writes skipped by DETACH.CFG");
    } else {
        splash_stage(4, "dbg: writing telemetry (first native write)");
        uno_dbg_write_bootenv();
        uno_dbg_write_bootlog();
        splash_stage(4, "dbg: telemetry written");
    }
    /* opt-in PCH TCO hardware-watchdog self-demo (DEBUG.CFG hw-wdt-selftest):
     * arm the TCO then cli-spin - only separate silicon can reset from there.
     * A no-op without the key / without a usable TCO.  See HWWATCHDOG.md §7. */
    uno_hw_wdt_boot_selftest();
#endif

    /* Security subsystem last: storage is up and (if it happened) detach has
     * remapped to the writable native volume, so unosecure's root-only store
     * lands on persistent media.  unosec_boot() seeds built-in roles / loads
     * accounts + the audit chain; unoscript_boot() brings the scripting runtime
     * up.  Both fail closed - a missing/read-only store degrades to an in-RAM,
     * deny-by-default posture rather than opening anything. */
    /* A STRANDED MACHINE STOPS HERE, WITH ITS DIAGNOSIS ON THE SCREEN.
     *
     * It has no system volume: the shell cannot load a module, the account
     * store cannot be read or seeded, and nothing below this line can do
     * anything but fail. Continuing was not harmless - unosec_boot() went
     * looking for a store on whatever volume was left, which on the Surface
     * Laptop Go meant another operating system's ESP through a driver that
     * hangs on it, and the boot wedged there with the real cause four steps
     * back. The splash already says what happened and what to do; hold that
     * picture instead of walking into subsystems that cannot succeed. */
    if (gDetachStranded) {
        uno_dbg_log("stranded: halting before security bring-up - no system "
                    "volume, and every subsystem below this point would be "
                    "reaching for a disk that is not ours");
        splash_stage(4, "detach failed - power off and remove the USB stick");
        for (;;) CPU_HALT();
    }
    splash_stage(4, "security (accounts / RBAC)");
#ifdef UNO_SECTEST
    /* build-time gate: prove the escalation decision flips deny->allow.  Runs
     * on a scratch store and resets the subsystem, so the real bring-up below
     * starts clean. */
    uno_dbg_log("unosec_selftest -> %s", unosec_selftest() ? "PASS" : "FAIL");
#endif
    unosec_boot();
    unoscript_boot();
    { void unossh_register_tests(void);      /* unossh.h, declared locally to
                                              * keep this file's includes as
                                              * they were */
      unossh_register_tests(); }             /* no-op in a production build */
    { void unoxfer_register_tests(void);     /* unoxfer.h, same reason         */
      unoxfer_register_tests(); }
}

/* ===========================================================================
 * input
 * ======================================================================== */
static void post_key_mod(short keycode, char ch, short mods)
{
#ifndef UNO_UUI                          /* legacy event queue; unoui uses the raw ring */
    Point p = { 0, 0 };
    long msg = ((long)(keycode & 0xFF) << 8) | (unsigned char)ch;
    uno_post_event(keyDown, msg, p, mods);
#else
    (void)keycode; (void)ch; (void)mods;
#endif
}
static void post_key(short keycode, char ch) { post_key_mod(keycode, ch, 0); }

/* ---- raw key ring: a platform-neutral (scan, unicode, mods) stream the
   unoui shell consumes directly. The legacy core uses the Mac-coded events
   posted below; both are filled, harmlessly.

   `mods` is a UI_MOD_* bitmask (unoui.h). It was a bare ctrl flag until the
   window manager needed Alt; uno_pc64_next_key() is now the ctrl-only wrapper
   so pc64_accounts.c and every other pre-modifier caller is untouched. ------ */
/* mirrors unoui.h's UI_MOD_* - this file is below the toolkit and does not
 * include it; the bits are the wire format of the ring. Keep in step. */
#define UI_MOD_SHIFT 1
#define UI_MOD_CTRL  2
#define UI_MOD_ALT   4
#define UI_MOD_GUI   8
/* the Mac modifier space map_key speaks has no logo/GUI bit: borrow a free
 * one so the funnel can carry all four the whole way to the ring. */
#define UNO_GUIKEY   0x2000

#define RAWK 32
static struct { int scan, uni, mods; } gRawK[RAWK];
static int gRawHead, gRawTail;

/* LIVE (held-now) modifier state. Two sources, picked the same way
 * poll_keyboard() picks its reader:
 *   - native PS/2 tracks make AND break, so it is authoritative;
 *   - the UEFI Ex path can only LATCH the KeyState carried by a keystroke, so
 *     a modifier held with no keys pressed reads stale until the next event.
 *     Firmware that never reports a modifier (pure ConIn, and USB HID until
 *     the usb lane exposes its boot-report modifier byte) simply reads 0 -
 *     hence the rule that every Alt binding keeps a ctrl-reachable fallback. */
static int gLiveMods;

static void raw_push(int scan, int uni, int mods)
{
    int n = (gRawTail + 1) % RAWK;
    if (n == gRawHead) return;
    gRawK[gRawTail].scan = scan; gRawK[gRawTail].uni = uni;
    gRawK[gRawTail].mods = mods; gRawTail = n;
}
int uno_pc64_next_key2(int *scan, int *uni, int *mods)
{
    if (gRawHead == gRawTail) return 0;
    *scan = gRawK[gRawHead].scan; *uni = gRawK[gRawHead].uni;
    *mods = gRawK[gRawHead].mods;
    gRawHead = (gRawHead + 1) % RAWK;
    return 1;
}
int uno_pc64_next_key(int *scan, int *uni, int *ctrl)
{
    int md;
    if (!uno_pc64_next_key2(scan, uni, &md)) return 0;
    *ctrl = (md & UI_MOD_CTRL) != 0;
    return 1;
}
static int native_kbd_present(void);          /* fwd (defined with the pollers) */
int uno_pc64_mods(void)
{
    /* A bound USB keyboard is the one poll_keyboard() is reading, and its boot
     * report carries make AND break for every modifier, so it is authoritative
     * whether attached or detached - the same standing gLiveMods has on the
     * firmware path, only with a real release edge. */
    if (uno_usb_hid_kbd_present()) return uno_usb_hid_mods();
    if (gDetached && !native_kbd_present()) return uno_ps2_mods();
    return gLiveMods;
}

/* Currently-held navigation/action keys (UNO_KH_* in hid_kbd.h), merged
 * across every live keyboard source.  0 on the pure firmware path - EFI
 * SimpleTextIn has no release edges, so callers (Duum) fall back to their
 * key-event repeat timers there. */
int uno_pc64_keys_held(void)
{
    int m = 0;
    if (uno_usb_hid_kbd_present()) m |= uno_usb_hid_keys_held();
    if (uno_i2c_hid_kbd_present()) m |= uno_i2c_hid_keys_held();
    if (gDetached && !native_kbd_present()) m |= uno_ps2_keys_held();
    return m;
}
void uno_pc64_mouse(int *x, int *y, int *btn) { *x = g_cx; *y = g_cy; *btn = g_prev_mb; }

/* wheel notches since the last call (+ = down); the shell turns these into
 * UI_EV_WHEEL, which is what scrolls lists, documents and the browser. */
int uno_pc64_wheel(void) { int z = g_wheel_acc; g_wheel_acc = 0; return z; }

/* Live pointer sample for a legacy blocking drag (Paint's GetMouse/StillDown
 * spin). Those apps loop reading the mouse WITHOUT returning to the main event
 * pump, so nothing would otherwise refresh the cursor - here we pump the pointer
 * once and present the frame so the drag both tracks and shows live. Returns the
 * button; fills fb-space coords. Wired to mac_compat's GetMouse via uno_mac_mouse. */
static void poll_pointer(void);          /* fwd (defined below) */
int uno_pc64_mac_mouse(short *h, short *v)
{
    poll_pointer();
    uno_pc64_present();
    if (h) *h = (short)g_cx;
    if (v) *v = (short)g_cy;
    return g_prev_mb;
}
/* One delay path (phase C). The TSC is calibrated at the very top of
 * uno_pc64_init(), before anything else asks for a delay, so from that point
 * on every wait in the system - attached or not - is ours. firmware Stall
 * survives only as the pre-calibration bootstrap, which is a window of exactly
 * one call (the calibration's own). */
void uno_pc64_delay_ms(int ms)
{
    if (ms <= 0) return;
    if (uno_native_tsc_ok())      uno_native_delay_us((unsigned long)ms * 1000);
    else if (!gDetached && gBS)   gBS->Stall((UINTN)ms * 1000);
}

#ifdef UNO_DEBUG
/* Interactive-SPECTEST key capture. map_key is the single funnel for every
 * keystroke, so latching here catches the REAL keyboard path - the one thing
 * synthetic injection can't prove works on a given laptop. Only armed inside
 * uno_pc64_dbg_key_wait(); nothing injects during that window, so only genuine
 * hardware keys are latched. */
static volatile int g_dbg_kcap, g_dbg_khave, g_dbg_kscan, g_dbg_kuni;
#endif

/* the Mac modifier space -> the ring's UI_MOD_* byte. cmdKey is what every
 * pre-modifier caller means by "ctrl", so both land on UI_MOD_CTRL. */
static int mods_to_ui(short mods)
{
    return ((mods & cmdKey)    ? UI_MOD_CTRL  : 0) |
           ((mods & shiftKey)  ? UI_MOD_SHIFT : 0) |
           ((mods & optionKey) ? UI_MOD_ALT   : 0) |
           ((mods & UNO_GUIKEY)? UI_MOD_GUI   : 0);
}

/* ...and back, for the native PS/2 reader, which already speaks UI_MOD_*. */
static short ps2_mods_to_mac(int md)
{
    return (short)(((md & UI_MOD_CTRL)  ? cmdKey    : 0) |
                   ((md & UI_MOD_SHIFT) ? shiftKey  : 0) |
                   ((md & UI_MOD_ALT)   ? optionKey : 0) |
                   ((md & UI_MOD_GUI)   ? UNO_GUIKEY: 0));
}

static void map_key(UINT16 scan, CHAR16 uni, short mods)
{
    int uim = mods_to_ui(mods);
#ifdef UNO_DEBUG
    if (g_dbg_kcap) { g_dbg_kscan = (int)scan; g_dbg_kuni = (int)uni; g_dbg_khave = 1; }
#endif
    gLiveMods = uim;                  /* latch: the best "held now" a keystroke
                                         can tell us on the firmware path */
    /* Ctrl+F10: the platform's GOP mode cycle (external monitors).  It used to
       be bare F10, which is the key every Windows-style menu bar answers to -
       UnoOffice's included - so a user opening a menu also changed the screen
       mode.  Consumed here, before the ring, so no app sees it as well. */
    if (scan == SCAN_F10 && (mods & cmdKey)) { cycle_mode(); return; }
    raw_push((int)scan, (int)uni, uim);
    mods = (short)(mods & ~UNO_GUIKEY);   /* the borrowed bit is ours, not Mac's */
    switch (scan) {                           /* Mac keycode + arrow ASCII */
    case SCAN_LEFT:  post_key_mod(0x7B, 0x1C, mods); return;
    case SCAN_RIGHT: post_key_mod(0x7C, 0x1D, mods); return;
    case SCAN_UP:    post_key_mod(0x7E, 0x1E, mods); return;
    case SCAN_DOWN:  post_key_mod(0x7D, 0x1F, mods); return;
    case SCAN_ESC:   post_key_mod(0x35, 0x1B, mods); return;
    case SCAN_DELETE: post_key_mod(0x33, 0x08, mods); return;
    }
    /* Ctrl+letter arrives as a control code (^S = 0x13) - normalize. Gate on
       cmdKey specifically: Alt or Shift alone never produces a control code,
       and normalizing on them would rewrite Tab/Enter out from under the shell. */
    if ((mods & cmdKey) && uni >= 1 && uni <= 26 && uni != 0x0D && uni != 0x0A &&
        uni != 0x08 && uni != 0x09)
        uni = (CHAR16)(uni - 1 + 'a');
    switch (uni) {
    case 0x0D: case 0x0A: post_key_mod(0x24, 0x0D, mods); break;  /* Enter */
    case 0x08:            post_key_mod(0x33, 0x08, mods); break;  /* Backspace */
    case 0x09:            post_key_mod(0x30, 0x09, mods); break;  /* Tab */
    default:
        if (uni >= 32 && uni < 127) post_key_mod(0, (char)uni, mods);
    }
}

/* shared emit for the native HID keyboards (I2C-HID + USB HID): translate the
 * (EFI scan, unicode, mods) event into map_key's Mac-modifier space, which the
 * raw ring then carries as UI_MOD_* bits.
 *
 * `mods` is the full mask held when the key went down, so Alt+Tab, Alt+arrow
 * and the Win key reach the shell from a HID keyboard the same as from PS/2.
 * It used to pass ctrl alone, which is why every Alt binding needed a
 * ctrl-reachable twin on these two transports. `ctrl` is now redundant with
 * UI_MOD_CTRL and ignored here. */
static void hid_key_emit(int scan, int uni, int ctrl, int mods, void *ctx)
{ (void)ctx; (void)ctrl; map_key((UINT16)scan, (CHAR16)uni, ps2_mods_to_mac(mods)); }

/* 1 if a NATIVE keyboard (I2C-HID or USB HID) is bound - once one is, we drive
 * the keyboard from it and stop polling firmware ConIn (which on a touch device
 * like the Surface is what keeps the firmware on-screen keyboard drawn). */
static int native_kbd_present(void)
{ return uno_i2c_hid_kbd_present() || uno_usb_hid_kbd_present(); }

static void poll_keyboard(void)
{
    /* budget the drain: firmware exists whose ReadKeyStrokeEx returns
       SUCCESS forever with phantom "partial keystroke" data */
    int budget = 32;

    /* native HID keyboards work whether attached or detached, and take priority
     * over the firmware path when present */
    if (native_kbd_present()) {
        uno_i2c_hid_kbd_poll(hid_key_emit, 0);
        uno_usb_hid_kbd_poll(hid_key_emit, 0);
        return;
    }
    if (gDetached) {                       /* native PS/2 (M3) */
        int sc, uni, md;
        uno_ps2_pump();
        while (uno_ps2_next_key2(&sc, &uni, &md))
            map_key((UINT16)sc, (CHAR16)uni, ps2_mods_to_mac(md));
        return;
    }
    if (gKeyEx) {
        EFI_KEY_DATA kd;
        while (budget-- > 0 &&
               gKeyEx->ReadKeyStrokeEx(gKeyEx, &kd) == EFI_SUCCESS) {
            UINT32 ks = kd.KeyState.KeyShiftState;
            short mods = 0;
            if (ks & EFI_SHIFT_STATE_VALID) {
                if (ks & (EFI_LEFT_CONTROL_PRESSED | EFI_RIGHT_CONTROL_PRESSED))
                    mods |= cmdKey;
                if (ks & (EFI_LEFT_SHIFT_PRESSED | EFI_RIGHT_SHIFT_PRESSED))
                    mods |= shiftKey;
                if (ks & (EFI_LEFT_ALT_PRESSED | EFI_RIGHT_ALT_PRESSED))
                    mods |= optionKey;
                if (ks & (EFI_LEFT_LOGO_PRESSED | EFI_RIGHT_LOGO_PRESSED))
                    mods |= UNO_GUIKEY;
            }
            /* A partial keystroke (no scan, no char) is a modifier-only report:
               worthless as a key, but it is the ONLY release edge this path can
               ever see, so latch its state before dropping it. */
            if (!kd.Key.ScanCode && !kd.Key.UnicodeChar) {
                if (ks & EFI_SHIFT_STATE_VALID) gLiveMods = mods_to_ui(mods);
                continue;
            }
            map_key(kd.Key.ScanCode, kd.Key.UnicodeChar, mods);
        }
        return;
    }
    if (gST->ConIn) {
        EFI_INPUT_KEY k;
        while (budget-- > 0 &&
               gST->ConIn->ReadKeyStroke(gST->ConIn, &k) == EFI_SUCCESS)
            map_key(k.ScanCode, k.UnicodeChar, 0);
    }
}

#ifdef UNO_DEBUG
/* Pump the real keyboard for up to timeout_ms and return the first key, so an
 * interactive conformance check can confirm the physical keyboard reaches the
 * OS on THIS machine. Returns 1 with *scan/*uni set, or 0 on timeout. Bounded
 * and heartbeat-fed: an unattended batch run that leaves this unanswered simply
 * times out (the check records SKIP) - it can never hang the machine. */
int uno_pc64_dbg_key_wait(int timeout_ms, int *scan, int *uni)
{
    unsigned long long t0 = uno_dbg_uptime_ms();
    g_dbg_khave = 0; g_dbg_kcap = 1;
    while ((int)(uno_dbg_uptime_ms() - t0) < timeout_ms) {
        poll_keyboard();
        if (g_dbg_khave) {
            g_dbg_kcap = 0;
            if (scan) *scan = g_dbg_kscan;
            if (uni)  *uni  = g_dbg_kuni;
            return 1;
        }
        uno_pc64_delay_ms(10);
        uno_dbg_heartbeat();
    }
    g_dbg_kcap = 0;
    return 0;
}
#endif

static void pointer_moved_clicked(int mb)
{
#ifndef UNO_UUI                          /* legacy path; unoui reads g_cx/g_cy/g_prev_mb */
    uno_set_mouse((short)g_cx, (short)g_cy, (Boolean)mb);
#endif
    if (mb != g_prev_mb) {
#ifndef UNO_UUI
        Point p; p.h = (short)g_cx; p.v = (short)g_cy;
        uno_post_event(mb ? mouseDown : mouseUp, 0, p, 0);
#endif
        g_prev_mb = mb;
    }
}

static void clamp_cursor(void)
{
    if (g_cx < 0) g_cx = 0;
    if (g_cx > FB_W - 1) g_cx = FB_W - 1;
    if (g_cy < 0) g_cy = 0;
    if (g_cy > FB_H - 1) g_cy = FB_H - 1;
}

/* Per-instance LATCHED button state. UEFI GetState returns EFI_NOT_READY when
   there's no new input, so a held button is only reported on the press frame;
   we must remember it until the release frame or the click "doesn't work". */
static int gAbsBtn[MAXPTR], gPtrBtn[MAXPTR];

/* INJECTED pointer states are QUEUED, one applied per poll.
 *
 * poll_pointer() rebuilds `mb` from the hardware every frame and commits it, so
 * a button set by uno_pc64_inject_pointer() was cleared within one frame -
 * before the shell's own sample could ever see it. Injected clicks therefore
 * moved the cursor and pressed nothing.
 *
 * Holding the press for a few frames fixed a SINGLE click and broke a burst.
 * A remote driver sends `pointer x y 1` then `pointer x y 0` then the next
 * pair, all within milliseconds; with a hold, the second press arrived while
 * the first release was still pending and cancelled it. The shell then saw one
 * continuous press that MOVED from the first control to the second - a drag,
 * not two clicks - and correctly did nothing, because a button only fires when
 * the release lands on the control the press started on.
 *
 * A queue is the honest model: the shell consumes pointer state one sample at
 * a time, so injected state must be produced one sample at a time. Each entry
 * is applied for INJ_DWELL polls, which guarantees every transition is
 * observed, in order, at the position it was meant for. Bursts serialise
 * instead of collapsing, and the ordering the caller wrote is the ordering the
 * shell sees.
 *
 * The queue drops when full rather than overwriting: losing the newest click is
 * recoverable, silently losing a RELEASE leaves a phantom held button. */
#define INJ_Q      32
#define INJ_DWELL  2            /* polls each queued state is held           */
static struct { int x, y, btn; } g_injq[INJ_Q];
static int g_injq_head, g_injq_tail, g_inj_btn, g_inj_dwell;

static void poll_pointer(void)
{
    int i, mb = 0, moved = 0;

    /* native I2C-HID trackpad (when built in + present): its absolute coords
       take priority over the firmware pointer path */
    if (uno_i2c_hid_present()) {
        static int accx, accy;                 /* sub-pixel remainder         */
        int dx = 0, dy = 0, b = 0;
        if (uno_i2c_hid_poll(&dx, &dy, &b) || b) {
            /* Deltas arrive in pad-normalised units (32767 across the pad).
             * POINTER SPEED lives here: a full swipe of the pad should cross
             * roughly one and a half screens, which is the ratio a laptop
             * touchpad wants. Mapping the pad's absolute position onto the
             * screen instead - what this did before - made a centimetre of
             * finger travel cross the whole display.
             * The remainder accumulates so slow, precise movement still
             * tracks rather than rounding away to nothing. */
            /* 64-bit intermediate: dx*uno_fb_w*g_ptr_speed overflows int32 on a
             * wide (1920) desktop at speed 300 (2.3e9 > INT_MAX), which wrapped
             * negative and flung the cursor backward on the X1's high-DPI panel.
             * The accumulated result stays small, so only the product needs 64-bit. */
            accx += (int)((long long)dx * uno_fb_w * g_ptr_speed / 100);
            accy += (int)((long long)dy * uno_fb_h * g_ptr_speed / 100);
            { int mvx = accx / (32767 * 2), mvy = accy / (32767 * 2);
              accx -= mvx * (32767 * 2);
              accy -= mvy * (32767 * 2);
              if (mvx || mvy) {
                  g_cx += mvx; g_cy += mvy;
                  clamp_cursor();
                  g_have_pointer = 1; moved = 1;
              } }
            if (b) mb |= 1;
        }
    }

    /* absolute pointers (touchpads, tablets): position is absolute. Only the
       FIRST instance that reports new data drives the cursor this frame, so
       two devices (touchpad + TrackPoint) never fight over the position. */
    for (i = 0; i < gNAbs; i++) {
        EFI_ABSOLUTE_POINTER_STATE st;
        if (gAbs[i]->GetState(gAbs[i], &st) != EFI_SUCCESS) continue;   /* no change */
        /* AbsolutePointer has no left/right split: bit0 is a touch. */
        gAbsBtn[i] = st.ActiveButtons ? 1 : 0;                          /* latch */
        /* An instance only gets to drive the cursor if its REPORTED POSITION
         * ACTUALLY CHANGED since we last looked.
         *
         * GetState() is specified to return EFI_NOT_READY when there is nothing
         * new, and the loop used to treat "it returned SUCCESS" as "it moved".
         * Firmware that answers SUCCESS every poll with the same stale
         * coordinates then owns the cursor permanently: it sets `moved`, which
         * locks the relative pointer below out of the frame entirely, and yanks
         * the cursor back toward its fixed point whenever that point is more
         * than the dead-zone away. On a machine with THREE absolute instances
         * and one simple pointer - a Surface Laptop Go - the symptom is a
         * cursor that mostly tracks the touchpad and intermittently jumps.
         * Comparing raw coordinates costs two words per instance and does not
         * care what the firmware returns. */
        {
            int fresh = !gAbsSeen[i] ||
                        st.CurrentX != gAbsLastX[i] || st.CurrentY != gAbsLastY[i];
            gAbsLastX[i] = st.CurrentX; gAbsLastY[i] = st.CurrentY; gAbsSeen[i] = 1;
            if (!moved && fresh) {
            UINT64 rx = gAbs[i]->Mode->AbsoluteMaxX - gAbs[i]->Mode->AbsoluteMinX;
            UINT64 ry = gAbs[i]->Mode->AbsoluteMaxY - gAbs[i]->Mode->AbsoluteMinY;
            if (rx && ry && gOutW > 0 && gOutH > 0) {
                int sx = (int)(((st.CurrentX - gAbs[i]->Mode->AbsoluteMinX) * gModeW) / rx);
                int sy = (int)(((st.CurrentY - gAbs[i]->Mode->AbsoluteMinY) * gModeH) / ry);
                int tx = (sx - (int)gOffX) * uno_fb_w / gOutW;   /* pad pos in fb coords */
                int ty = (sy - (int)gOffY) * uno_fb_h / gOutH;
                /* Direct absolute mapping: correct for a genuine absolute device
                   (usb-tablet, touchscreen, 2-in-1 digitizer) - the cursor goes
                   exactly where the pen/finger is - with a 1px dead-zone to
                   suppress firmware jitter. The previous 0.75 EMA "low-pass" is
                   what read as floaty on the Surface; dropping it removes the lag
                   without breaking absolute positioning or tap-to-position. */
                int dxx = tx - g_cx, dyy = ty - g_cy;
                /* `moved` means "this frame's cursor position has been decided",
                 * so only claim it when the position really did change. An
                 * instance jittering inside the dead-zone otherwise blocks the
                 * relative pointer every frame while moving nothing itself. */
                if (dxx > 1 || dxx < -1) { g_cx = tx; moved = 1; }
                if (dyy > 1 || dyy < -1) { g_cy = ty; moved = 1; }
                if (moved) { clamp_cursor(); g_have_pointer = 1; }
            }
            }
        }
    }

    /* relative pointers (mice, TrackPoint): sub-count accumulation so slow
       motion still moves; only the first mover drives the cursor. */
    for (i = 0; i < gNPtr; i++) {
        EFI_SIMPLE_POINTER_STATE st;
        if (gPtr[i]->GetState(gPtr[i], &st) != EFI_SUCCESS) continue;
        gPtrBtn[i] = (st.LeftButton ? 1 : 0) | (st.RightButton ? 2 : 0); /* latch */
        if (st.RelativeMovementZ) {          /* the wheel, in Z resolution units */
            int zdiv = (int)(gPtr[i]->Mode->ResolutionZ ? gPtr[i]->Mode->ResolutionZ : 1);
            int notch;
            gAccZ[i] += (int)st.RelativeMovementZ;
            notch = gAccZ[i] / zdiv;
            gAccZ[i] -= notch * zdiv;
            /* EFI reports Z positive when the wheel is rolled FORWARD (away),
             * which scrolls the view UP - unoui's wheel is + for down. */
            g_wheel_acc -= notch;
        }
        if (!moved && (st.RelativeMovementX || st.RelativeMovementY)) {
            int div = (int)(gPtr[i]->Mode->ResolutionX ? gPtr[i]->Mode->ResolutionX : 1);
            int mv;
            gAccX[i] += (int)st.RelativeMovementX * 3;   /* ~3 px per mm */
            gAccY[i] += (int)st.RelativeMovementY * 3;
            mv = gAccX[i] / div; gAccX[i] -= mv * div; g_cx += mv;
            mv = gAccY[i] / div; gAccY[i] -= mv * div; g_cy += mv;
            clamp_cursor();
            g_have_pointer = 1; moved = 1;
        }
    }

    /* native PS/2 mouse (M3, post-detach; the fw loops above are empty then) */
    if (gDetached) {
        int dx, dy, pb;
        uno_ps2_pump();
        uno_ps2_mouse(&dx, &dy, &pb);
        g_wheel_acc += uno_ps2_mouse_wheel();   /* IntelliMouse Z, + = down */
        if (dx || dy) {
            g_cx += dx; g_cy += dy;
            clamp_cursor();
            g_have_pointer = 1;
        }
        mb |= pb;
    }

    /* native USB HID mouse (relative deltas + buttons) */
    if (uno_usb_hid_present()) {
        int dx = 0, dy = 0, ub = 0;
        if (uno_usb_hid_mouse_poll(&dx, &dy, &ub)) {
            if (dx || dy) {
                g_cx += dx; g_cy += dy;
                clamp_cursor();
                g_have_pointer = 1;
            }
            mb |= ub;
        }
        g_wheel_acc += uno_usb_hid_wheel();     /* boot-report byte 3 */
    }

    /* a click on ANY device's ANY button counts (clickpads report the whole
       surface as one button, sometimes on a different instance/bit). The mask
       keeps left (bit0) and right (bit1) apart so the shell can act on a
       right-click; everything downstream that just wants "is a button down"
       tests the whole mask, which is unchanged behaviour. */
    for (i = 0; i < gNAbs; i++) mb |= gAbsBtn[i];
    for (i = 0; i < gNPtr; i++) mb |= gPtrBtn[i];

    /* Injected state: advance the queue at most one entry per dwell window, so
     * every transition gets its own sample. See INJ_Q above. */
    if (g_inj_dwell > 0) g_inj_dwell--;
    else if (g_injq_tail != g_injq_head) {
        g_cx = g_injq[g_injq_tail].x;
        g_cy = g_injq[g_injq_tail].y;
        g_inj_btn = g_injq[g_injq_tail].btn;
        g_injq_tail = (g_injq_tail + 1) % INJ_Q;
        clamp_cursor();
        g_have_pointer = 1;
        g_inj_dwell = INJ_DWELL;
    }
    mb |= g_inj_btn;

    pointer_moved_clicked(mb);
}

void uno_pc64_poll(void)
{
    static int first = 1;
    if (first) stage_mark2(1, 0x00FFFF00);    /* yellow: core init survived */
    poll_keyboard();
    if (first) stage_mark2(2, 0x00FF00FF);    /* magenta: keyboard poll survived */
    poll_pointer();
    if (first) { stage_mark2(3, 0x00FF8000); first = 0; }  /* orange: pointer too */
    uno_snd_poll();                 /* keep the PCM ring ahead of the hardware */
#ifdef UNO_PORT_POLL
    { void uno_port_poll(void); uno_port_poll(); }   /* the port's per-frame work */
#endif
}

/* ===========================================================================
 * present - cursor composited at fb resolution, rows scaled + centred
 * ======================================================================== */
static const char *kCursor[] = {
    "B","BB","BWB","BWWB","BWWWB","BWWWWB","BWWWWWB","BWWWWWWB",
    "BWWWWBBBB","BWWBWB","BWB BWB","BB  BWB","B    BWB","      BWB","       BB", 0
};

/* returns the source row for fb row y, cursor applied if it crosses it */
static const fb_px *cursor_row(int y, const fb_px *src)
{
    int r = y - g_cy, c;
    const char *row;
    if (!g_have_pointer || r < 0 || r >= 15 || !kCursor[r]) return src;
    for (c = 0; c < FB_W; c++) gCurRow[c] = src[c];
    row = kCursor[r];
    for (c = 0; row[c]; c++) {
        int xx = g_cx + c;
        if (xx < 0 || xx >= FB_W) continue;
        if (row[c] == 'B')      gCurRow[xx] = FB_RGB(0, 0, 0);
        else if (row[c] == 'W') gCurRow[xx] = FB_RGB(0xFF, 0xFF, 0xFF);
    }
    return gCurRow;
}

/* Build one scaled+swizzled output row into dst[a..b] (Blt pixel order:
 * 0x00RRGGBB). Shared by the banded Blt path. */
static void build_out_row(UINT32 *dst, int sy, int a, int b)
{
    const fb_px *sh = gShadow + sy * FB_W;
    int x;
    if (gSwapRB) {
        for (x = a; x <= b; x++) {
            fb_px p = sh[gColMap[x]];         /* 0xAABBGGRR -> 0x00RRGGBB */
            dst[x] = ((p & 0xFF) << 16) | (p & 0xFF00) | ((p >> 16) & 0xFF);
        }
    } else {
        for (x = a; x <= b; x++) dst[x] = sh[gColMap[x]] & 0x00FFFFFF;
    }
}

/* Present via GOP Blt(), coalescing vertically contiguous dirty output rows
 * into one rectangular Blt each (Surface anomaly fix). Every row in a band is
 * built across the band's UNION column span so the rectangle Blt reads no
 * uninitialised cells; a band flushes when the dirty run breaks or it fills
 * BLT_BAND_H rows. */
static UINT32 gBltBand[BLT_BAND_H * GROW_W];
static void blt_present_banded(const fb_px *fb, int fbw, int fbh)
{
    int oy;
    int rows = 0, band_oy0 = 0, band_ox0 = 0, band_ox1 = -1;
    int rsy[BLT_BAND_H], rox0[BLT_BAND_H], rox1[BLT_BAND_H];
    (void)fb; (void)fbh;
    for (oy = 0; oy <= gOutH; oy++) {
        int dirty = 0, ox0 = 0, ox1 = -1, sy = 0;
        if (oy < gOutH) {
            sy = gRowMap[oy];
            if (gDirtyRow[sy]) {
                ox0 = (int)(((long long)gDirtyX0[sy] * gOutW) / fbw) - 1;
                ox1 = (int)(((long long)(gDirtyX1[sy] + 1) * gOutW) / fbw) + 1;
                if (ox0 < 0) ox0 = 0;
                if (ox1 > gOutW - 1) ox1 = gOutW - 1;
                if (ox1 >= ox0) dirty = 1;
            }
        }
        /* flush the current band when this row isn't dirty, or the band is
         * full, or we've run off the end */
        if (rows && (!dirty || rows == BLT_BAND_H)) {
            int k, w = band_ox1 - band_ox0 + 1;
            for (k = 0; k < rows; k++)
                build_out_row(gBltBand + k * gOutW, rsy[k], band_ox0, band_ox1);
            gGop->Blt(gGop, gBltBand + band_ox0, EfiBltBufferToVideo,
                      0, 0,
                      gOffX + (UINT32)band_ox0, gOffY + (UINT32)band_oy0,
                      (UINTN)w, (UINTN)rows, (UINTN)gOutW * 4);
            rows = 0; band_ox1 = -1;
        }
        if (dirty) {
            if (rows == 0) { band_oy0 = oy; band_ox0 = ox0; band_ox1 = ox1; }
            else { if (ox0 < band_ox0) band_ox0 = ox0; if (ox1 > band_ox1) band_ox1 = ox1; }
            rsy[rows] = sy; rox0[rows] = ox0; rox1[rows] = ox1; rows++;
            (void)rox0; (void)rox1;
        }
    }
}

/* cursor Y at the last present, so a cursor-only frame can bound its scan to
 * the union of the old and new cursor bands instead of the whole framebuffer. */
static int g_cur_prev_y = -1;
static int g_present_conly;             /* set by uno_pc64_present_cursor()    */
#ifdef UNO_PORT_PRESENT
/* The port scales the changed part of the picture onto the screen itself (q8b: on the
 * GPU). 1 = done; 0 = not available; -1 = it just failed, so the screen may be behind
 * the dirty flags and everything must be redrawn. */
int UNO_PORT_PRESENT(const fb_px *px, int w, int h, const unsigned char *dirty, const short *x0, const short *x1,
                     int ox, int oy, int ow, int oh, int swap);
#endif

void uno_pc64_present(void)
{
    int x, oy, sy, fbw = FB_W, fbh = FB_H, any_dirty = 0, built_sy = -1;
    int built_ox0 = 0, built_ox1 = -1;
    int sy0 = 0, sy1 = fbh - 1;
    {
        static int first = 1;
        if (first) { stage_mark2(0, 0x000080FF); first = 0; }  /* gray -> blue */
    }

    /* Cursor-only frame: the framebuffer is unchanged except that the pointer
       moved, so only rows in the union of the previous and current cursor bands
       (15px tall) can differ from the shadow. Bound pass 1 to that band and mark
       every other row clean - turning a full-screen ~W*H compare (millions of
       pixels at 1920x1200, every mouse move) into a scan of ~30 rows. Only when
       the shadow is valid; otherwise fall through to a full scan. */
    if (g_present_conly && gShadowValid) {
        int a = (g_cur_prev_y < 0) ? g_cy : g_cur_prev_y, b = g_cy;
        if (a > b) { int t = a; a = b; b = t; }
        a -= 1; b += 15 + 1;
        if (a < 0) a = 0;
        if (b > fbh - 1) b = fbh - 1;
        sy0 = a; sy1 = b;
        for (sy = 0; sy < fbh; sy++) gDirtyRow[sy] = 0;   /* rows outside band clean */
    }
    g_present_conly = 0;
    g_cur_prev_y = g_cy;

    /* pass 1: composite the cursor into each source row, and record BOTH that
       the row changed and the column extent that changed.  Scanning inward
       from each end finds the extent without walking the whole row twice. */
    for (sy = sy0; sy <= sy1; sy++) {
        const fb_px *src = cursor_row(sy, fb + sy * fbw);
        fb_px *sh = gShadow + sy * fbw;
        int x0 = 0, x1 = fbw - 1;
        if (gShadowValid) {
            while (x0 <= x1 && src[x0] == sh[x0]) x0++;
            if (x0 > x1) { gDirtyRow[sy] = 0; continue; }   /* row unchanged */
            while (x1 > x0 && src[x1] == sh[x1]) x1--;
        }
        gDirtyRow[sy] = 1;
        gDirtyX0[sy] = (short)x0;
        gDirtyX1[sy] = (short)x1;
        any_dirty = 1;
        for (x = x0; x <= x1; x++) sh[x] = src[x];
    }

    /* nothing changed since the last present: skip the VRAM write pass entirely
       (common - a drag only touches a few rows, an idle frame touches none). */
    if (!any_dirty) { gShadowValid = 1; uno_pc64_delay_ms(1); return; }

#ifdef UNO_PORT_PRESENT
    x = UNO_PORT_PRESENT(gShadow, fbw, fbh, gDirtyRow, gDirtyX0, gDirtyX1,
                         (int)gOffX, (int)gOffY, gOutW, gOutH, gSwapRB);
    if (x > 0) { gShadowValid = 1; uno_pc64_delay_ms(1); return; }
    if (x < 0) for (sy = 0; sy < fbh; sy++) { gDirtyRow[sy] = 1; gDirtyX0[sy] = 0; gDirtyX1[sy] = (short)(fbw - 1); }
#endif

    /* Surface Blt anomaly: on the Surface, present ran ~3x SLOWER than its own
     * blt bench predicted (163-227 ms vs ~62 ms) with 77 hitches/pass, while
     * the X1 and Latitude matched their benches. The bench does one Blt per
     * row; so does the loop below - so the culprit is per-Blt() firmware
     * overhead, and that machine's is high. Fix: coalesce vertically
     * contiguous dirty output rows into ONE Blt of a rectangle (union column
     * span, Delta stride), turning ~hundreds of Blt calls per frame into a
     * handful. Direct-store machines are unaffected (their per-row 64-bit
     * store path has no per-row call overhead to amortise). */
    if (gUseBlt || gBltFast) {
        blt_present_banded(fb, fbw, fbh);
        gShadowValid = 1;
        uno_pc64_delay_ms(1);
        return;
    }

    /* pass 2: for each output row whose source row changed, build the scaled
       output row (nearest-neighbour via gColMap) and write the filled span */
    for (oy = 0; oy < gOutH; oy++) {
        const fb_px *sh;
        UINT32 dy;
        int ox0, ox1, n;
        sy = gRowMap[oy];
        if (!gDirtyRow[sy]) continue;
        /* Map the changed SOURCE span to output columns. gColMap is monotonic
         * (ox -> ox*fbw/gOutW), so invert it and widen by a guard pixel each
         * way to absorb the rounding rather than reasoning about it. */
        ox0 = (int)(((long long)gDirtyX0[sy] * gOutW) / fbw) - 1;
        ox1 = (int)(((long long)(gDirtyX1[sy] + 1) * gOutW) / fbw) + 1;
        if (ox0 < 0) ox0 = 0;
        if (ox1 > gOutW - 1) ox1 = gOutW - 1;
        if (ox1 < ox0) continue;
        n = ox1 - ox0 + 1;
        /* At an integer/fractional upscale several output rows map to the same
         * source row; the scaled gRow they need is identical, so build it only
         * when the source row actually changes (~Nx fewer gather+swizzle passes). */
        if (sy != built_sy) {
            sh = gShadow + sy * fbw;
            if (gSwapRB) {
                for (x = ox0; x <= ox1; x++) {
                    fb_px p = sh[gColMap[x]];   /* 0xAABBGGRR -> 0x00RRGGBB */
                    gRow[x] = ((p & 0xFF) << 16) | (p & 0xFF00) | ((p >> 16) & 0xFF);
                }
            } else {
                for (x = ox0; x <= ox1; x++) gRow[x] = sh[gColMap[x]] & 0x00FFFFFF;
            }
            built_sy = sy;
            built_ox0 = ox0; built_ox1 = ox1;
        } else if (ox0 < built_ox0 || ox1 > built_ox1) {
            /* same source row, wider span than we built last time - rebuild */
            sh = gShadow + sy * fbw;
            if (gSwapRB) {
                for (x = ox0; x <= ox1; x++) {
                    fb_px p = sh[gColMap[x]];
                    gRow[x] = ((p & 0xFF) << 16) | (p & 0xFF00) | ((p >> 16) & 0xFF);
                }
            } else {
                for (x = ox0; x <= ox1; x++) gRow[x] = sh[gColMap[x]] & 0x00FFFFFF;
            }
            built_ox0 = ox0; built_ox1 = ox1;
        }
        dy = gOffY + (UINT32)oy;
        /* WIDER STORES: on an uncached framebuffer each store is its own bus
         * transaction, so transaction COUNT dominates. Two pixels per 64-bit
         * store roughly halves them. The source values are read individually,
         * so gRow's alignment is irrelevant - only the destination has to be
         * 8-byte aligned. (The Blt path returned earlier; this loop is the
         * linear-framebuffer direct-store path only.) */
        {
            volatile UINT32 *dst = gVram + dy * gStride + gOffX + (UINT32)ox0;
            const UINT32 *src = gRow + ox0;
            int i = 0;
            if (((uintptr_t)dst & 7) && i < n) { dst[0] = src[0]; i = 1; }
            for (; i + 1 < n; i += 2)
                *(volatile UINT64 *)(dst + i) =
                    ((UINT64)src[i + 1] << 32) | (UINT64)src[i];
            for (; i < n; i++) dst[i] = src[i];
        }
    }
    gShadowValid = 1;
    /* light pacing only - the main loop already sleeps 16 ms on idle frames, so
       an 8 ms tail here just added latency to every interactive (drag) frame. */
    uno_pc64_delay_ms(1);
}

/* Present a frame in which ONLY the pointer moved (the shell's cursor-only
 * path): identical to uno_pc64_present() but bounds the compare pass to the
 * cursor band. Falls back to a full present when the shadow is not valid. */
void uno_pc64_present_cursor(void)
{
    g_present_conly = 1;
    uno_pc64_present();
}

/* ===========================================================================
 * PC speaker (Sound Manager backend, pc64_io.c) - PIT channel 2
 * ======================================================================== */
static int midi_hz(int midi)
{
    static const int kRatio[12] = {     /* round(4096 * 2^(i/12)) */
        4096, 4340, 4598, 4871, 5161, 5468,
        5793, 6137, 6502, 6889, 7298, 7732
    };
    int n = midi - 69, oct = 0, hz;
    while (n < 0)  { n += 12; oct--; }
    while (n >= 12){ n -= 12; oct++; }
    hz = (440 * kRatio[n]) >> 12;
    while (oct > 0) { hz <<= 1; oct--; }
    while (oct < 0) { hz >>= 1; oct++; }
    return hz;
}

void uno_pc64_snd_note(int midi)
{
    int hz = midi_hz(midi);
    unsigned divisor;
    if (uno_snd_active()) { uno_snd_note(midi); return; }   /* real DAC first */
    if (hz < 20) { return; }
    divisor = 1193182u / (unsigned)hz;
    if (divisor > 0xFFFF) divisor = 0xFFFF;
    outb(0x43, 0xB6);                       /* ch2, lo/hi, square wave */
    outb(0x42, (unsigned char)(divisor & 0xFF));
    outb(0x42, (unsigned char)(divisor >> 8));
    outb(0x61, (unsigned char)(inb(0x61) | 0x03));   /* gate + data on */
}

void uno_pc64_snd_quiet(void)
{
    if (uno_snd_active()) { uno_snd_quiet(); return; }
    outb(0x61, (unsigned char)(inb(0x61) & ~0x03));
}

/* ===========================================================================
 * power + wall clock (UEFI runtime services) + the startup chime
 * ======================================================================== */
static EFI_RUNTIME_SERVICES *rts(void) { return (EFI_RUNTIME_SERVICES *)gST->RuntimeServices; }

/* ONE power policy for both operations (phase C of the detach plan; the two
 * used to disagree about ordering and about which fallback they had).
 *
 * The rule, in one sentence: while ATTACHED prefer the firmware, once DETACHED
 * prefer our own registers - and either way finish with the other one before
 * halting.
 *
 * The plan's line was "prefer native CF9 with runtime ResetSystem as fallback",
 * and native-first unconditionally is NOT what landed here. ResetSystem, while
 * the firmware is alive, is also its chance to flush a pending NVRAM write and
 * run whatever the platform does on the way down; CF9 is a hard platform reset
 * that skips all of it. Reordering that to save a branch would trade a real
 * (if rare) correctness property for tidiness. Post-EBS the argument reverses -
 * there is no firmware left to do any of that, and the runtime service is a
 * best-effort call into code whose boot-time half is gone - so native goes
 * first there. That is one policy expressed once, which is what the plan was
 * actually asking for.
 *
 * ONE ASYMMETRY, and it is not a lapse. The rule above applies to RESET only.
 * Power-off always tries the firmware first, because ACPI S5 entry is terminal
 * BY CONSTRUCTION: uno_acpi_poweroff() takes interrupts down with `cli` before
 * uacpi_enter_sleep_state, and on failure it returns with them still down.
 * Anything running after it - a runtime-service call, a halt loop - then runs
 * on a machine that can no longer be interrupted, which turns a failed
 * shutdown into a hang. So S5 stays last, where the code that wrote it assumed
 * it would be. Reordering it to satisfy a symmetry is how this function got
 * its first bug.
 *
 * `off` selects power-off (EfiResetShutdown / ACPI S5) over reset (CF9 /
 * EfiResetCold). Never returns. */
static void power_down(int off)
{
    uno_dbg_mark_clean();           /* debug build: not a crash, don't salvage */
    { void unolog_shutdown(void); unolog_shutdown(); }
                                    /* system log: the last write-out. The FAT
                                       cache is write-back, so without this the
                                       tail of the log - which on a deliberate
                                       shutdown is the part explaining why -
                                       dies with the machine. */

    /* RESET: every NATIVE mechanism first, and the firmware's ResetSystem LAST.
     *
     * The previous order put ResetSystem first while attached, on the argument
     * that it is the firmware's chance to flush a pending NVRAM write before
     * the machine goes down. That argument assumed the call RETURNS when it
     * cannot do the job. Metal says otherwise: on the Surface Laptop Go
     * `ResetSystem(EfiResetCold)` never comes back at all, so the entire
     * fallback chain below it - CF9, the i8042 pulse, the FADT reset register,
     * and the message telling the operator what happened - was unreachable. The
     * screen keeps the frame that was up when Restart was pressed, which is
     * exactly how it was reported: "restart freezes".
     *
     * This file already states the principle; it was just never applied to the
     * firmware call. From pc64_native.c, on why the CF9 helper is split in two:
     *
     *     "a reset routine that never returns cannot be first in any such order"
     *
     * ResetSystem is such a routine on at least one machine we own, so it goes
     * last, where a hang costs nothing we still needed. The native mechanisms
     * all return, so each can fall through to the next.
     *
     * WHAT THIS GIVES UP, stated plainly: on firmware that caches NVRAM writes
     * until ResetSystem, a boot-entry change made just before a restart (the
     * `bootnext` verb, the installer's makeboot) could be lost, because CF9 is
     * a hard platform reset that skips the firmware's shutdown path. That is a
     * real if narrow cost. It buys a machine that can restart at all, which is
     * the trade this hardware forces. POWER-OFF is left alone - F14 has
     * positive evidence that ResetSystem RETURNS there, and changing an order
     * on no evidence is the mistake that reopened F14 in the first place. */
    if (!off) {
        ulog_err(LF_KERNEL, "power: restart requested");
        uno_dbg_log("power: reset - trying CF9");
        uno_native_reset_try();     /* CF9; returns if the board ignored it */
        uno_dbg_log("power: CF9 ignored - trying the i8042 pulse");
        uno_native_kbd_reset_pulse();
#ifdef UNO_ACPI
        uno_dbg_log("power: i8042 ignored - trying the ACPI FADT reset register");
        uno_acpi_reset();           /* returns only if there is no usable reset reg */
        uno_dbg_log("power: FADT reset ignored - firmware ResetSystem is all that is left");
#endif
    }

    /* POWER-OFF: ACPI S5 FIRST, the firmware LAST - the same order the reset
     * path above uses, and now for the same proven reason.
     *
     * This used to call ResetSystem(EfiResetShutdown) first, on the recorded
     * evidence that it RETURNS on the machine that could not power off, so
     * everything after it would still run. That evidence came from an ATTACHED
     * Surface Laptop Go. On 2026-08-23 the same laptop, DETACHED, showed the
     * opposite: SYSTEM.LOG ends at "unolog stopping", which is the FIRST line
     * power_down() writes, and nothing downstream ever executed. The firmware
     * call does not ignore the request and return here - it never comes back,
     * exactly as ResetSystem(EfiResetCold) already does on this hardware.
     *
     * So the ACPI S5 write, which is ours and always returns on failure, goes
     * first. uno_acpi_poweroff() restores interrupts before returning now, so
     * it is no longer terminal by construction and no longer has to be last,
     * which was the entire argument for the old order. */
    /* THE LAST CHANCE TO WRITE ANYTHING DOWN, and the reason F14 has survived
     * three metal runs without an explanation.
     *
     * unolog_shutdown() ran at the TOP of this function, before a single line
     * of the power chain existed - so every line saying which mechanism was
     * tried and what it did was appended to a ring that nothing would ever
     * flush again, and died with the machine. On a box whose shutdown does not
     * work, that is precisely the evidence you came for.
     *
     * Everything below this point is terminal: ACPI S5 drops interrupts and
     * does not give them back, ResetSystem(Cold) may never return, and the
     * halt loop certainly does not. So flush HERE, where the attempts that
     * returned are known and there is still a machine able to write.
     *
     * The lines are ERR rather than debug on purpose: they are kept at the
     * default level, so a production machine that will not switch off leaves
     * the same account a debug one does. */
    ulog_err(LF_KERNEL, "power: %s is the last mechanism left",
             "the firmware's ResetSystem - which on some hardware never returns");
    unolog_flush();
    /* SAY SO ON THE SCREEN, and say it BEFORE the last mechanism runs.
     *
     * Two reasons for the order. Leaving whatever frame was last drawn sitting
     * there - "Shutting down..." that never goes away - is indistinguishable
     * from a crash to somebody standing at the machine, which is exactly how
     * the Surface's hang reads. And ACPI S5 below is terminal BY CONSTRUCTION:
     * it drops interrupts and returns with them still down, so anything drawn
     * after it runs on a machine that can no longer be interrupted. Drawing
     * first means the message is already up if S5 fails, and costs only a
     * sub-second flash of it if S5 succeeds. */
    {
        int W = fb_width(), H = fb_height();
        const char *l1 = off ? "You can switch this machine off now."
                             : "Restart failed - hold the power button.";
        const char *l2 = "The firmware refused every method we have.";
        fb_fill_rect(0, 0, W, H, FB_RGB(10, 14, 34));
        { int x = (W - fb_text_w(l1)) / 2; if (x < 0) x = 0;
          fb_text(x, H / 2 - 10, l1, FB_RGB(255, 210, 90), -1); }
        { int x = (W - fb_text_w(l2)) / 2; if (x < 0) x = 0;
          fb_text(x, H / 2 + 10, l2, FB_RGB(150, 170, 225), -1); }
        uno_pc64_present();
    }
    /* The message is on the screen BEFORE the first terminal mechanism, not
     * after it. S5 is supposed to RETURN when the board ignores it - and on
     * the Surface Laptop Go it does not: uacpi_enter_sleep_state() prepared
     * the state, entered it, and never came back, so a message drawn after
     * it would never be drawn at all. Costs a sub-second flash on hardware
     * where the shutdown works, which is the trade this file already made
     * for the reset path. */
#ifdef UNO_ACPI
    if (off) {
        uno_dbg_log("power: shutdown - trying ACPI S5");
        uno_acpi_poweroff();        /* returns only if the board ignored it */
        uno_dbg_log("power: S5 did not take - the firmware is next");
    }
#endif
    /* RESET: the firmware's ResetSystem, last, exactly as the ordering note
     * above says it should be - and as, until now, it was NOT. Reordering
     * ResetSystem out of first place moved the call into an `if (off)` block,
     * so the reset path stopped calling it AT ALL: a machine whose CF9, i8042
     * pulse and FADT reset register are all ignored printed "hold the power
     * button" without ever asking the firmware, which is the one mechanism
     * left that might have worked. The message above is already on screen, so
     * a call that never returns costs nothing, and one that does falls through
     * to the halt below exactly as before. */
    if (!off) {
        uno_dbg_log("power: native resets ignored - firmware ResetSystem(Cold)");
        rts()->ResetSystem(EfiResetCold, 0, 0, 0);
        uno_dbg_log("power: ResetSystem returned - firmware ignored it too");
    }
    /* POWER-OFF: the firmware's ResetSystem, LAST - see the ordering note
     * above. It may never return on this hardware, which is exactly why the
     * operator message is already on screen and S5 has already had its turn. */
    if (off) {
        uno_dbg_log("power: ResetSystem(Shutdown), the last mechanism left");
        rts()->ResetSystem(EfiResetShutdown, 0, 0, 0);
        ulog_err(LF_KERNEL, "power: firmware ResetSystem(Shutdown) returned - "
                            "nothing left to try");
        unolog_flush();
    }
    for (;;) CPU_HALT();
}

void uno_pc64_shutdown(void) { power_down(1); }
void uno_pc64_restart(void)  { power_down(0); }

/* Wall-clock time: the CMOS RTC, always (phase C, "exactly one clock path").
 *
 * This used to read firmware GetTime while attached and the CMOS once
 * detached, which meant the clock could STEP at the moment of detach - the two
 * sources are the same silicon, but the firmware applies its own timezone and
 * daylight-saving fields on top and we do not. A machine whose clock jumps
 * halfway through boot is a machine whose logs cannot be ordered, and the
 * ZimaBlade's day-slow CMOS battery already made timestamps hard enough to
 * trust (see the metal notes in pc64/UNOAUTOMATE-REQUESTS.md).
 *
 * The RTC is real hardware on every x86 target including QEMU, and post-detach
 * it was already the only source, so unifying costs nothing and removes a
 * runtime-service dependency from the attached window as well. */
int uno_pc64_time(int *y, int *mo, int *d, int *h, int *mi, int *s)
{
    return uno_native_rtc_read(y, mo, d, h, mi, s);
}
int uno_pc64_set_time(int y, int mo, int d, int h, int mi, int s)
{
    return uno_native_rtc_write(y, mo, d, h, mi, s);
}

/* PRODUCTION since 2026-08-03: the URC `bootnext` / `makeboot` verbs reach
 * these, and unoautomate now ships in production behind the automate.system
 * capability (unoauto_gate.h).  Boot-order authoring is KERNEL-tier there -
 * it decides what the machine runs next time it starts. */
/* unoautomate remote `bootnext`: set the UEFI BootNext variable so the machine
 * boots Boot#### option `n` on the next reset without the operator touching the
 * firmware menu.  Only meaningful while ATTACHED (runtime SetVariable live -
 * the Yoga driver box builds -DUNO_NO_DETACH).  1 on EFI_SUCCESS, else 0. */
int uno_pc64_set_bootnext(unsigned int n)
{
    static EFI_GUID gv = { 0x8BE4DF61, 0x93CA, 0x11d2,
        { 0xAA, 0x0D, 0x00, 0xE0, 0x98, 0x03, 0x2B, 0x8C } };  /* EFI_GLOBAL_VARIABLE */
    CHAR16 name[9] = { 'B', 'o', 'o', 't', 'N', 'e', 'x', 't', 0 };
    UINT16 v = (UINT16)n;
    EFI_STATUS (*setvar)(CHAR16 *, EFI_GUID *, UINT32, UINTN, void *);
    if (gDetached || !gST || !rts()->SetVariable) return 0;
    setvar = (EFI_STATUS (*)(CHAR16 *, EFI_GUID *, UINT32, UINTN, void *))rts()->SetVariable;
    /* NON_VOLATILE | BOOTSERVICE_ACCESS | RUNTIME_ACCESS */
    return setvar(name, &gv, 0x1 | 0x2 | 0x4, 2, &v) == EFI_SUCCESS ? 1 : 0;
}

static void bootname16(CHAR16 *wn, int idx)
{
    static const char hx[] = "0123456789ABCDEF";
    wn[0]='B'; wn[1]='o'; wn[2]='o'; wn[3]='t';
    wn[4]=(CHAR16)(unsigned char)hx[(idx>>12)&15]; wn[5]=(CHAR16)(unsigned char)hx[(idx>>8)&15];
    wn[6]=(CHAR16)(unsigned char)hx[(idx>>4)&15];  wn[7]=(CHAR16)(unsigned char)hx[idx&15];
    wn[8]=0;
}

/* Walk the firmware's boot menu: the `i`-th entry of BootOrder (0-based).
 * Fills the Boot#### number, its description (ASCII, '?' for the rest) and
 * whether it is active. Returns 1, 0 past the end, -1 when the variables are
 * out of reach (detached, or no firmware). The URC `boots` and `bootto` verbs
 * are the callers: a name is something an operator can type, while a number
 * changes whenever an installer rewrites the menu. */
int uno_pc64_boot_entry(int i, unsigned int *num, char *desc, int cap, int *active)
{
    static EFI_GUID gv = { 0x8BE4DF61, 0x93CA, 0x11d2,
        { 0xAA, 0x0D, 0x00, 0xE0, 0x98, 0x03, 0x2B, 0x8C } };
    typedef EFI_STATUS (*GETV)(CHAR16 *, EFI_GUID *, UINT32 *, UINTN *, void *);
    static CHAR16 bo[] = { 'B','o','o','t','O','r','d','e','r', 0 };
    static unsigned short order[128];
    static unsigned char v[2048];
    CHAR16 bn[9];
    UINTN sz = sizeof order;
    UINT32 at;
    GETV getv;
    int k;
    if (gDetached || !gST || !rts()->GetVariable) return -1;
    getv = (GETV)rts()->GetVariable;
    if (getv(bo, &gv, &at, &sz, order) != EFI_SUCCESS) return -1;
    if (i < 0 || (UINTN)i >= sz / 2) return 0;
    if (num) *num = order[i];
    if (active) *active = 0;
    if (cap > 0) desc[0] = 0;
    bootname16(bn, order[i]);
    sz = sizeof v;
    /* EFI_LOAD_OPTION: u32 attributes, u16 path length, then the description */
    if (getv(bn, &gv, &at, &sz, v) != EFI_SUCCESS || sz < 8) return 1;
    if (active) *active = v[0] & 1;
    for (k = 0; k < cap - 1 && (UINTN)(6 + 2 * k + 1) < sz; k++) {
        int c = v[6 + 2 * k] | (v[7 + 2 * k] << 8);
        if (!c) break;
        desc[k] = (c >= 32 && c < 127) ? (char)c : '?';
    }
    if (cap > 0) desc[k] = 0;
    return 1;
}

/* Author a UEFI Boot#### entry that boots `efi_path` (e.g.
 * "\\EFI\\BOOT\\BOOTX64.EFI") from a partition just created on the disk whose
 * whole-disk device path is `disk_dp`.  The firmware hasn't re-read the new GPT,
 * so there is no partition handle - a HD() media node is hand-built from the
 * partition's LBA range + GPT unique GUID (the installer's technique).  Splices
 * into BootOrder (make_default = boot it first).  1 on success; attached only.
 * The remote install-to-internal-disk path (REMOTE.md) wraps this. */
int uno_pc64_add_boot_entry(const void *disk_dp, unsigned long long first_lba,
                            unsigned long long last_lba, const unsigned char part_guid[16],
                            const char *desc, const char *efi_path, int make_default)
{
    static EFI_GUID gv = { 0x8BE4DF61, 0x93CA, 0x11d2,
        { 0xAA, 0x0D, 0x00, 0xE0, 0x98, 0x03, 0x2B, 0x8C } };
    typedef EFI_STATUS (*SETV)(CHAR16 *, EFI_GUID *, UINT32, UINTN, void *);
    typedef EFI_STATUS (*GETV)(CHAR16 *, EFI_GUID *, UINT32 *, UINTN *, void *);
    static unsigned char lo[1024];
    unsigned char hd[42], *p = lo;
    const unsigned char *dp = disk_dp;
    SETV setv; GETV getv;
    int i, dlen = 0, guard = 64, dsl, fplen, fnode, idx = -1, freeslot = -1;
    unsigned long long size;
    UINTN losz;

    if (gDetached || !gST || !disk_dp || !desc || !efi_path) return 0;
    setv = (SETV)rts()->SetVariable; getv = (GETV)rts()->GetVariable;
    if (!setv || !getv) return 0;

    while (dp && guard-- > 0 && dp[0] != 0x7F) {          /* whole-disk path length */
        int l = dp[2] | (dp[3] << 8); if (l < 4) return 0; dlen += l; dp += l;
    }
    for (i = 0; i < 42; i++) hd[i] = 0;                   /* HD() media node */
    hd[0]=0x04; hd[1]=0x01; hd[2]=0x2A; hd[3]=0x00; hd[4]=1;   /* Hard-Drive, len 42, part #1 */
    for (i = 0; i < 8; i++) hd[8 + i] = (unsigned char)(first_lba >> (8 * i));
    size = last_lba - first_lba + 1;
    for (i = 0; i < 8; i++) hd[16 + i] = (unsigned char)(size >> (8 * i));
    for (i = 0; i < 16; i++) hd[24 + i] = part_guid[i];
    hd[40]=2; hd[41]=2;                                   /* MBRType GPT, SigType GUID */

    for (dsl = 0; desc[dsl]; dsl++) ;
    for (fplen = 0; efi_path[fplen]; fplen++) ;
    fnode = 4 + 2 * (fplen + 1);
    if ((size_t)(4 + 2 + 2 * (dsl + 1) + dlen + 42 + fnode + 4) > sizeof lo) return 0;

    for (i = 0; i < 0x100; i++) {                         /* find a Boot#### slot */
        static unsigned char v[512]; UINTN sz = sizeof v; UINT32 at; CHAR16 bn[9];
        EFI_STATUS gs;
        bootname16(bn, i);
        gs = getv(bn, &gv, &at, &sz, v);
        if (gs == EFI_SUCCESS) {
            if (sz > 8) { const CHAR16 *d = (const CHAR16 *)(v + 6); int m = 1, j;
                for (j = 0; j <= dsl; j++) {
                    CHAR16 want = (j < dsl) ? (CHAR16)(unsigned char)desc[j] : 0;
                    if (d[j] != want) { m = 0; break; } }
                if (m) { idx = i; break; } }
        } else if (gs == EFI_NOT_FOUND) {
            if (freeslot < 0) freeslot = i;               /* genuinely empty     */
        }
        /* Any other status - notably EFI_BUFFER_TOO_SMALL for a foreign entry
         * larger than v[512] (long device paths + vendor data) - means the slot
         * is OCCUPIED. The old code treated that as free and overwrote an OEM /
         * recovery boot entry. Skip it. */
    }
    if (idx < 0) idx = freeslot;
    if (idx < 0) return 0;

    p[0]=1; p[1]=0; p[2]=0; p[3]=0; p += 4;               /* LOAD_OPTION: ACTIVE */
    { int fpl = dlen + 42 + fnode + 4; *p++ = (unsigned char)fpl; *p++ = (unsigned char)(fpl >> 8); }
    for (i = 0; i < dsl; i++) { *p++ = (unsigned char)desc[i]; *p++ = 0; } *p++ = 0; *p++ = 0;
    for (i = 0; i < dlen; i++) *p++ = ((const unsigned char *)disk_dp)[i];
    for (i = 0; i < 42; i++) *p++ = hd[i];
    *p++ = 4; *p++ = 4; *p++ = (unsigned char)fnode; *p++ = (unsigned char)(fnode >> 8);
    for (i = 0; i <= fplen; i++) { *p++ = (unsigned char)efi_path[i]; *p++ = 0; }
    *p++ = 0x7F; *p++ = 0xFF; *p++ = 4; *p++ = 0;
    losz = (UINTN)(p - lo);

    { CHAR16 bn[9]; bootname16(bn, idx);
      if (setv(bn, &gv, 0x7, losz, lo) != EFI_SUCCESS) return 0; }
    {
        static UINT16 bo[130], nbo[130];
        UINTN sz = sizeof(UINT16) * 128; UINT32 at; int n = 0, m = 0;
        EFI_STATUS gs;
        CHAR16 bon[10] = {'B','o','o','t','O','r','d','e','r',0};
        gs = getv(bon, &gv, &at, &sz, bo);
        if (gs == EFI_SUCCESS) n = (int)(sz / 2);
        else if (gs != EFI_NOT_FOUND) {
            /* BootOrder exists but we could not read it (too small for >128
             * entries, or a device error). Rewriting it now with only our own
             * entry would ORPHAN every other OS. Leave it alone - the Boot####
             * entry we just wrote is still selectable from the firmware menu. */
            return 1;
        }
        if (make_default) nbo[m++] = (UINT16)idx;
        for (i = 0; i < n && m < 128; i++) if (bo[i] != (UINT16)idx) nbo[m++] = bo[i];
        if (!make_default && m < 128) nbo[m++] = (UINT16)idx;
        if (setv(bon, &gv, 0x7, (UINTN)m * 2, nbo) != EFI_SUCCESS) return 0;
    }
    return 1;
}

/* a short rising arpeggio played after the splash completes (PC speaker,
   or the HDA/AC'97 DAC when one is up - pumped in slices so the PCM ring
   stays ahead of the hardware through the note gaps) */
void uno_pc64_chime(void)
{
    static const int notes[] = { 60, 64, 67, 72 };   /* C E G C */
    int i, j;
    for (i = 0; i < 4; i++) {
        uno_pc64_snd_note(notes[i]);
        for (j = 0; j < 10; j++) { uno_pc64_delay_ms(11); uno_snd_poll(); }
    }
    uno_pc64_snd_quiet();
    for (j = 0; j < 4; j++) { uno_pc64_delay_ms(11); uno_snd_poll(); }  /* release tail */
}

/* Physical base of the active GOP framebuffer, 0 if there is none.  Read-only
 * accessor for code that must recognise the scanout aperture and leave it
 * alone - unodevices refuses to BAR-size the device holding it (DEVICES.md
 * §3), since scanout reads that range continuously and a decode gap glitches
 * or hangs real panels.  The UNO_DEBUG-only uno_pc64_dbg_display() reports the
 * same base among much else; this is the production-safe one-value form. */
unsigned long long uno_pc64_fb_phys(void)
{
    return gGop ? (unsigned long long)gGop->Mode->FrameBufferBase : 0ull;
}

/* ===========================================================================
 * EFI Simple File System - read FAT (incl. FAT32) / local disks the firmware
 * mounted, the same firmware-as-BIOS approach as GOP. pc64_fs.c wraps this as
 * volumes 1.. (the RAM disk is volume 0). Read-only.
 * ======================================================================== */
typedef struct _EFI_FILE_PROTOCOL EFI_FILE_PROTOCOL;
struct _EFI_FILE_PROTOCOL {
    UINT64 Revision;
    EFI_STATUS (*Open)(EFI_FILE_PROTOCOL *, EFI_FILE_PROTOCOL **, CHAR16 *, UINT64, UINT64);
    EFI_STATUS (*Close)(EFI_FILE_PROTOCOL *);
    EFI_STATUS (*Delete)(EFI_FILE_PROTOCOL *);
    EFI_STATUS (*Read)(EFI_FILE_PROTOCOL *, UINTN *, void *);
    EFI_STATUS (*Write)(EFI_FILE_PROTOCOL *, UINTN *, void *);
    EFI_STATUS (*GetPosition)(EFI_FILE_PROTOCOL *, UINT64 *);
    EFI_STATUS (*SetPosition)(EFI_FILE_PROTOCOL *, UINT64);
    EFI_STATUS (*GetInfo)(EFI_FILE_PROTOCOL *, EFI_GUID *, UINTN *, void *);
    EFI_STATUS (*SetInfo)(EFI_FILE_PROTOCOL *, EFI_GUID *, UINTN, void *);
    EFI_STATUS (*Flush)(EFI_FILE_PROTOCOL *);
};
typedef struct _EFI_SIMPLE_FS EFI_SIMPLE_FS;
struct _EFI_SIMPLE_FS {
    UINT64 Revision;
    EFI_STATUS (*OpenVolume)(EFI_SIMPLE_FS *, EFI_FILE_PROTOCOL **);
};
typedef struct {
    UINT64 Size, FileSize, PhysicalSize;
    EFI_TIME Create, Access, Modify;
    UINT64 Attribute;                    /* bit 0x10 = directory */
    CHAR16 FileName[1];
} EFI_FILE_INFO;

static EFI_GUID gSfsGuid = { 0x964e5b22, 0x6459, 0x11d2,
                             { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };
static EFI_HANDLE gFsH[16]; static UINTN gNFs; static int gFsScanned;

static void efifs_scan(void)
{
    EFI_HANDLE *b = 0; UINTN n = 0, i;
    if (gFsScanned) return; gFsScanned = 1;
#ifdef UNO_FW_BOOT_DISK_ONLY
    return;           /* blkdev.c already serves the one disk this port may touch */
#endif
    if (gBS->LocateHandleBuffer(2 /*ByProtocol*/, &gSfsGuid, 0, &n, &b) == EFI_SUCCESS && b) {
        for (i = 0; i < n && gNFs < 16; i++) gFsH[gNFs++] = b[i];
        gBS->FreePool(b);
    }
}
static EFI_FILE_PROTOCOL *fs_root(int vol)
{
    EFI_SIMPLE_FS *sfs; EFI_FILE_PROTOCOL *root = 0;
    efifs_scan();
    if (vol < 0 || vol >= (int)gNFs) return 0;
    if (gBS->HandleProtocol(gFsH[vol], &gSfsGuid, (void **)&sfs) != EFI_SUCCESS) return 0;
    if (sfs->OpenVolume(sfs, &root) != EFI_SUCCESS) return 0;
    return root;
}
static void a_from16(char *d, const CHAR16 *s, int max)
{ int i; for (i = 0; i < max - 1 && s[i]; i++) d[i] = (s[i] > 0 && s[i] < 128) ? (char)s[i] : '?'; d[i] = 0; }
static void a_to16(CHAR16 *d, const char *s, int max)
{ int i; for (i = 0; i < max - 1 && s[i]; i++) d[i] = (unsigned char)s[i]; d[i] = 0; }

int  uno_efifs_volumes(void) { efifs_scan(); return (int)gNFs; }

/* BPB volume serial of a firmware SFS volume, for de-duplicating it against a
 * native FAT mount of the same partition.  The firmware File-System-Info does
 * not expose it, and re-reading the boot sector via the SFS parent Block-IO is
 * more than the dedup is worth here: in practice the native stack and firmware
 * SFS reach DISJOINT media on the machines we target (native AHCI SATA vs the
 * firmware-only USB boot stick behind xHCI), so 0 = "unknown, don't dedupe" is
 * correct.  If a future machine mounts one partition both ways, wire this to a
 * real boot-sector read. */
unsigned int uno_efifs_serial(int vol) { (void)vol; return 0; }

int uno_efifs_snapshot(int vol, char (*names)[32], int maxn)
{
    EFI_FILE_PROTOCOL *root = fs_root(vol); int cnt = 0;
    static unsigned char info[1024];
    if (!root) return 0;
    for (;;) {
        UINTN sz = sizeof info;
        if (root->Read(root, &sz, info) != EFI_SUCCESS || sz == 0) break;
        { EFI_FILE_INFO *fi = (EFI_FILE_INFO *)info;
          if (!(fi->Attribute & 0x10) && fi->FileName[0] != '.') {
              if (cnt < maxn) { a_from16(names[cnt], fi->FileName, 32); cnt++; }
          } }
    }
    root->Close(root);
    return cnt;
}

/* Same, for a SUBDIRECTORY.  The app registry needs to enumerate APPS\, and
 * before this the only listing the firmware backend offered was of a volume's
 * root - which is why uno_fs_list_begin has no path parameter.  Iterating a
 * subdirectory is the same loop with one Open in front of it.
 *
 * Returns the TOTAL entry count, which may exceed maxn: a caller that silently
 * truncated would present a missing app as "it did not install". */
int uno_efifs_snapshot_dir(int vol, const char *dir, char (*names)[32], int maxn)
{
    EFI_FILE_PROTOCOL *root = fs_root(vol), *d = 0;
    static unsigned char info[1024];
    CHAR16 wd[96];
    int cnt = 0;
    if (!root) return 0;
    if (!dir || !*dir) { root->Close(root); return 0; }
    a_to16(wd, dir, 96);
    if (root->Open(root, &d, wd, 1, 0) != EFI_SUCCESS || !d)
        { root->Close(root); return 0; }
    for (;;) {
        UINTN sz = sizeof info;
        if (d->Read(d, &sz, info) != EFI_SUCCESS || sz == 0) break;
        { EFI_FILE_INFO *fi = (EFI_FILE_INFO *)info;
          if (!(fi->Attribute & 0x10) && fi->FileName[0] != '.') {
              if (cnt < maxn) a_from16(names[cnt], fi->FileName, 32);
              cnt++;
          } }
    }
    d->Close(d);
    root->Close(root);
    return cnt;
}
/* Read `max` bytes from byte `off`.  The media decoders stream through this
 * so a song never has to be resident; SetPosition does the seek. */
long uno_efifs_read_at(int vol, const char *name, long off,
                       unsigned char *buf, long max)
{
    EFI_FILE_PROTOCOL *root = fs_root(vol), *f = 0; CHAR16 wn[80]; long total = 0;
    if (!root) return -1;
    a_to16(wn, name, 80);
    if (root->Open(root, &f, wn, 1, 0) != EFI_SUCCESS || !f) { root->Close(root); return -1; }
    if (off > 0 && f->SetPosition(f, (UINT64)off) != EFI_SUCCESS) {
        f->Close(f); root->Close(root); return -1;
    }
    while (total < max) {
        UINTN sz = (UINTN)(max - total);
        if (f->Read(f, &sz, buf + total) != EFI_SUCCESS || sz == 0) break;
        total += (long)sz;
    }
    f->Close(f); root->Close(root);
    return total;
}

long uno_efifs_read(int vol, const char *name, unsigned char *buf, long max)
{
    return uno_efifs_read_at(vol, name, 0, buf, max);
}

/* Write `len` bytes to `name` on a firmware SFS volume, replacing it (so the
 * new file is EXACTLY len bytes - delete any existing file first, since the EFI
 * Write does not truncate).  1 on success, 0 on failure / short write.  Legal
 * only while boot services are live (fw SFS dies at detach); traverses existing
 * subdirs (e.g. "EFI\\BOOT\\BOOTX64.EFI") but creates no directories.  This is
 * what makes an attached machine's USB stick writable - the A/B OS-update path
 * in the unoautomate remote channel (see REMOTE.md) rides on it. */
/* Write `buf`/`len` fully into an already-open CREATE handle. Returns 1 iff every
 * byte landed. Shared by the temp-file and fallback paths below. */
static int efifs_write_all(EFI_FILE_PROTOCOL *f, const unsigned char *buf, long len)
{
    long done = 0;
    while (done < len) {
        UINTN sz = (UINTN)(len - done);
        if (f->Write(f, &sz, (void *)(buf + done)) != EFI_SUCCESS || sz == 0) break;
        done += (long)sz;
    }
    f->Flush(f);
    return done == len;
}

long uno_efifs_write(int vol, const char *name, const unsigned char *buf, long len)
{
    /* EFI_FILE_INFO_ID - the GUID SetInfo takes to rename a file (distinct from
     * the Simple-FS protocol GUID above). */
    static EFI_GUID gFileInfoGuid = { 0x09576e92, 0x6d3f, 0x11d2,
                                      { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };
    EFI_FILE_PROTOCOL *root = fs_root(vol), *f = 0; CHAR16 wn[80], wtmp[84]; long i;
    const UINT64 MODE_RW     = 3;                        /* READ|WRITE          */
    const UINT64 MODE_CREATE = 0x8000000000000003ULL;    /* CREATE|READ|WRITE   */
    int base;
    if (!root) return 0;
    a_to16(wn, name, 80);
    /* Old behaviour deleted the target BEFORE writing the replacement: a failed
     * create or a power loss mid-write then destroyed the only copy - fatal on
     * the A/B OS-update path (REMOTE.md), which replaces BOOTX64.EFI in place.
     * Instead write the full new content to "<name>.new" first, so a complete
     * copy exists on disk before the original is touched, then rename over the
     * original. If the firmware can't rename, fall back to the in-memory buffer
     * (which we still hold) - never worse than the old path. */
    { char tmpn[84]; long k = 0;
      for (k = 0; name[k] && k < 79; k++) tmpn[k] = name[k];
      tmpn[k++] = '.'; tmpn[k++] = 'n'; tmpn[k++] = 'e'; tmpn[k++] = 'w'; tmpn[k] = 0;
      a_to16(wtmp, tmpn, 84); }

    if (root->Open(root, &f, wtmp, MODE_RW, 0) == EFI_SUCCESS && f) { f->Delete(f); f = 0; }
    if (root->Open(root, &f, wtmp, MODE_CREATE, 0) != EFI_SUCCESS || !f) {
        root->Close(root); return 0;
    }
    if (!efifs_write_all(f, buf, len)) { f->Delete(f); root->Close(root); return 0; }
    /* temp holds the full new content; the original is still intact here. */

    /* basename of `name` (rename sets the file's name within its own directory) */
    for (base = 0, i = 0; name[i]; i++) if (name[i] == '\\' || name[i] == '/') base = (int)i + 1;

    { EFI_FILE_PROTOCOL *old = 0;
      if (root->Open(root, &old, wn, MODE_RW, 0) == EFI_SUCCESS && old) { old->Delete(old); }
      /* rename temp -> original via SetInfo{FileName=basename} */
      { unsigned char ib[sizeof(EFI_FILE_INFO) + sizeof(CHAR16) * 80];
        EFI_FILE_INFO *fi = (EFI_FILE_INFO *)ib; UINTN isz; int j;
        for (j = 0; j < (int)sizeof ib; j++) ib[j] = 0;
        for (j = 0; name[base + j] && j < 79; j++) fi->FileName[j] = (unsigned char)name[base + j];
        fi->FileName[j] = 0;
        isz = sizeof(EFI_FILE_INFO) + (UINTN)(j + 1) * sizeof(CHAR16);
        fi->Size = isz;
        if (f->SetInfo(f, &gFileInfoGuid, isz, fi) == EFI_SUCCESS) {
            f->Close(f); root->Close(root); return 1;      /* renamed into place */
        }
      }
    }
    /* firmware refused the rename: create the original and write from memory (the
     * classic path), then drop the temp. */
    f->Close(f);
    { EFI_FILE_PROTOCOL *dst = 0; int ok;
      if (root->Open(root, &dst, wn, MODE_CREATE, 0) != EFI_SUCCESS || !dst) {
          root->Close(root); return 0;
      }
      ok = efifs_write_all(dst, buf, len);
      dst->Close(dst);
      if (root->Open(root, &f, wtmp, MODE_RW, 0) == EFI_SUCCESS && f) { f->Delete(f); }
      root->Close(root);
      return ok ? 1 : 0;
    }
}

#ifdef UNO_DEBUG
/* ===========================================================================
 * debug-build platform accessors + synthetic input (uno_debug.c / stress)
 * ======================================================================== */
void uno_pc64_dbg_display(unsigned long long *base, int *w, int *h,
                          int *stride, int *pixfmt, int *useblt,
                          int *dtw, int *dth, int *outw, int *outh)
{
    if (base)   *base   = gGop ? gGop->Mode->FrameBufferBase : 0;
    if (w)      *w      = (int)gModeW;
    if (h)      *h      = (int)gModeH;
    if (stride) *stride = (int)gStride;
    if (pixfmt) *pixfmt = gGop ? (int)gGop->Mode->Info->PixelFormat : -1;
    if (useblt) *useblt = gUseBlt;
    if (dtw)    *dtw    = uno_fb_w;
    if (dth)    *dth    = uno_fb_h;
    if (outw)   *outw   = gOutW;
    if (outh)   *outh   = gOutH;
}

void uno_pc64_dbg_invalidate(void) { gShadowValid = 0; }

/* Direct-store VRAM write bandwidth in KB/s (0 if unavailable). Same loop the
 * env-block bench uses, exposed so the P3 MTRR experiment can measure the fb
 * before AND after flipping it to WC. */
unsigned long uno_pc64_dbg_vram_kbs(void)
{
    volatile UINT32 *vp;
    unsigned long n, i;
    unsigned long long t0, tv, tpm = uno_dbg_tsc_per_ms();
    if (gUseBlt || !gVram || gModeH <= 80 || !tpm) return 0;
    vp = gVram + (unsigned)(gModeH - 64) * gStride;
    n = (unsigned long)gStride * 64u;
    if (n > (1u << 20)) n = 1u << 20;
    t0 = uno_native_rdtsc();
    for (i = 0; i < n; i++) vp[i] = 0xFF102040u + (UINT32)i;
    tv = uno_native_rdtsc() - t0;
    uno_pc64_dbg_bench_cleanup();
    return tv ? (unsigned long)((n * 4ull) * tpm / tv) : 0;
}

/* P3: apply the opt-in WC-framebuffer MTRR rebuild, benching before/after so
 * the operator sees whether it worked. Only meaningful while attached with a
 * linear fb (the whole point is the uncached linear-store path). */
int uno_pc64_mtrr_wc_experiment(void)
{
    unsigned long before, after;
    unsigned long long base = gGop ? gGop->Mode->FrameBufferBase : 0;
    unsigned long long size = gGop ? gGop->Mode->FrameBufferSize : 0;
    if (gUseBlt || !gVram || !base || !size) {
        uno_dbg_net_trace("mtrr-wc: no linear framebuffer (Blt/absent) - skipping");
        return -1;
    }
    before = uno_pc64_dbg_vram_kbs();
    uno_dbg_net_trace("mtrr-wc: fb %llx size %llx, direct write BEFORE = %lu KB/s",
                      base, size, before);
    if (uno_pc64_mtrr_wc_fb(base, size) != 0) return -1;   /* refused; logged */
    after = uno_pc64_dbg_vram_kbs();
    uno_dbg_net_trace("mtrr-wc: direct write AFTER = %lu KB/s (%s)", after,
                      after > before + before / 2 ? "FASTER - WC took effect"
                      : "no gain - reverting for safety");
    if (!(after > before + before / 2)) {   /* no clear win: don't risk it */
        uno_pc64_mtrr_restore();
        return -1;
    }
    gShadowValid = 0;                        /* repaint under the new type */
    return 0;
}

/* P3 scouting: is the firmware's Blt() faster than our CPU stores?
 *
 * On every machine tested the framebuffer is uncached, so CPU stores crawl
 * (26-43 MB/s). The firmware blitter may use the GPU's DMA engine and bypass
 * that entirely - and `gUseBlt` is an existing, working present path, so if Blt
 * wins we get most of P3's benefit for free and without touching an MTRR.
 *
 * Measured the way we would actually USE it: one Blt per row, which is exactly
 * what the gUseBlt present path does. Returns 0 if Blt is unavailable (it needs
 * boot services, so it is gone once detached).
 *
 * Cleans up after itself - leaving a pattern on screen reads as framebuffer
 * corruption in operator photos, which is finding F10. */
int uno_pc64_dbg_blt_bench(unsigned long long *cycles, unsigned long *bytes)
{
    static UINT32 row[GROW_W];
    unsigned long long t0;
    UINT32 y, top;
    int rows = 64;
    if (!gGop || gDetached || gModeH <= (UINT32)rows + 8 || gModeW > GROW_W)
        return 0;
    for (y = 0; y < gModeW; y++) row[y] = 0x00202020;
    top = gModeH - (UINT32)rows;
    t0 = uno_native_rdtsc();
    for (y = 0; y < (UINT32)rows; y++)
        gGop->Blt(gGop, row, EfiBltBufferToVideo, 0, 0, 0, top + y, gModeW, 1, 0);
    *cycles = uno_native_rdtsc() - t0;
    *bytes  = (unsigned long)gModeW * (unsigned long)rows * 4u;
    return 1;
}

/* Erase whatever the benches painted along the bottom of the panel (F10). */
void uno_pc64_dbg_bench_cleanup(void)
{
    UINT32 black = 0, y, x, top;
    int rows = 72;
    if (!gGop || gModeH <= (UINT32)rows) return;
    top = gModeH - (UINT32)rows;
    if (!gDetached) {
        gGop->Blt(gGop, &black, EfiBltVideoFill, 0, 0, 0, top, gModeW, rows, 0);
    } else if (!gUseBlt && gVram) {
        for (y = top; y < gModeH; y++)
            for (x = 0; x < gModeW; x++) gVram[y * gStride + x] = 0;
    }
    gShadowValid = 0;               /* force a full repaint over the cleared band */
}

#endif /* UNO_DEBUG */

/* ---- synthetic-input LOCKOUT (the security UI) -----------------------------
 * While the security UI is modal - login gate, escalation consent sheet,
 * Accounts manager, the Remote Control arming panel - injected input is dropped
 * HERE, at the source, so no synthetic event can reach those dialogs by any
 * path.  A person at the keyboard approves an escalation; a remote peer does
 * not, even one holding automate.drive.  Without this, arming the URC channel
 * would be self-escalating: a link granted "control" could open the panel, tick
 * "Full access" and press Turn on, promoting itself to automate.system - and
 * could approve a consent sheet the local user is looking at.
 *
 * Set by modal_begin() in pc64_accounts.c and cleared unconditionally at the
 * top of every shell frame (pc64_uui.c).  The clear is deliberately the SHELL's
 * job rather than each dialog's: the modal helpers return from a dozen places,
 * and a lockout that leaked would silently kill automation for the rest of the
 * boot.  The shell loop only runs when no modal is up, so it cannot leak. */
static int g_inject_lock;

#ifdef UNO_DEBUG
int pc64_stress_cfg_flag(const char *key);        /* pc64_stress.c */
/* `ui-unlock` in DEBUG.CFG: let the harness drive the security dialogs anyway.
 * DEBUG-ONLY and opt-in, the same shape as `urc-auth` - without it the arming
 * flow (create an account, escalate, mint a token) cannot be exercised without
 * a human, a monitor and a mouse at the machine, so it would ship untested.
 * The lockout it defeats is verified separately, on a stick WITHOUT this key;
 * a production image has no DEBUG.CFG and cannot reach this path at all. */
static int ui_unlock(void)
{
    static int cached = -1;
    if (cached < 0) cached = pc64_stress_cfg_flag("ui-unlock") > 0;
    return cached;
}
#endif

void uno_pc64_input_lock(int on)
{
#ifdef UNO_DEBUG
    if (on && ui_unlock()) on = 0;                /* harness override, see above */
#endif
    g_inject_lock = on ? 1 : 0;
}
int  uno_pc64_input_locked(void) { return g_inject_lock; }

/* Synthetic input - PRODUCTION.  Keys go through the SAME map_key path real
 * firmware/native keys use; pointer moves through the same clamp + click
 * plumbing, so an injected event exercises the true input stack.  Ungated
 * because unoscript's `ui.*` automation surface (production) drives these,
 * capability-gated at that layer by unosecure (UI_INPUT); the stress driver and
 * the remote channel also call them. */
void uno_pc64_inject_key(int scan, int uni, int ctrl)
{
    if (g_inject_lock) return;               /* security dialog up - see above */
    map_key((UINT16)scan, (CHAR16)uni, ctrl ? cmdKey : 0);
}

void uno_pc64_inject_pointer(int x, int y, int btn)
{
    int n;
    if (g_inject_lock) return;               /* security dialog up - see above */
    n = (g_injq_head + 1) % INJ_Q;
    if (n == g_injq_tail) return;            /* full - drop, never overwrite  */
    g_injq[g_injq_head].x = x;
    g_injq[g_injq_head].y = y;
    g_injq[g_injq_head].btn = btn;
    g_injq_head = n;
}

/* file size, via seek-to-end (0xFFFF... is the spec's "end of file" position) */
long uno_efifs_size(int vol, const char *name)
{
    EFI_FILE_PROTOCOL *root = fs_root(vol), *f = 0; CHAR16 wn[80];
    UINT64 pos = 0; long n = -1;
    if (!root) return -1;
    a_to16(wn, name, 80);
    if (root->Open(root, &f, wn, 1, 0) != EFI_SUCCESS || !f) { root->Close(root); return -1; }
    if (f->SetPosition(f, 0xFFFFFFFFFFFFFFFFULL) == EFI_SUCCESS &&
        f->GetPosition(f, &pos) == EFI_SUCCESS)
        n = (long)pos;
    f->Close(f); root->Close(root);
    return n;
}
