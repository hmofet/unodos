/* q8b/urc.c - the remote channel (URC) on a board nobody is standing at.
 *
 * pc64's URC code is compiled unchanged with PRODUCTION rules: a client must
 * authenticate, and each verb needs its power. On a PC a person arms the
 * channel at the console and reads a one-off PIN off the screen. This board
 * usually has no keyboard, so the PIN comes from a file on the stick instead
 * (the UNO_URC_CFG seam in unoauto_gate.c):
 *
 *     \URC.CFG      urc-auth=<6 characters>     the PIN; no PIN, no channel
 *                   urc-system                  also grant reboot, bootto, put
 *
 * This file is the reader for that config, the clock and the log unoautomate
 * asks its platform for (it stands in for pc64/unoauto_compat.c, whose clock
 * is a call counter), the dead-man's switch, and the moment the channel opens.
 */
#include "q8b.h"
#include "../pc64/unoauto.h"
#include "../pc64/net.h"
#include "../pc64/pc64_fs.h"
#include "../pc64/pc64_http.h"
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

void unoauto_remote_boot(void);
int  unoauto_gate_armed(void);
const char *tls_entropy_name(void);
int  uno_fs_write(int vol, const char *name, const unsigned char *buf, long len);

/* ---- the port log ---------------------------------------------------------- */
static char g_log[8192];
static int  g_loglen;

/* The kernel channel's default sink (unoauto.c) is uno_dbg_log, so this is where
 * every kernel line ENDS: it must never call unoauto_log, or it calls itself
 * until the stack is gone. */
void uno_dbg_log(const char *fmt, ...)
{
    char t[200], line[232];
    va_list ap;
    int n;
    va_start(ap, fmt);
    vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    snprintf(line, sizeof line, "%7lu ms  %s\r\n", (unsigned long)q8b_ms(), t);
    n = (int)strlen(line);
    if (g_loglen + n < (int)sizeof g_log) { memcpy(g_log + g_loglen, line, (size_t)n); g_loglen += n; }
}

/* what this port's own files call: the log above, and any URC client listening */
void q8b_log(const char *fmt, ...)
{
    char t[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    unoauto_log(UA_CH_KERNEL, "%s", t);
}

static int boot_vol(void)
{
    int v, n = uno_fs_volumes();
    for (v = 1; v < n; v++)
        if (uno_fs_size(v, "EFI\\BOOT\\BOOTAA64.EFI") > 0) return v;
    return n > 1 ? 1 : -1;
}

void q8b_log_save(void)
{
    int v = boot_vol();
    if (v > 0) uno_fs_write(v, "Q8BLOG.TXT", (const unsigned char *)g_log, g_loglen);
}

/* ---- what unoautomate asks its platform for --------------------------------- */
void uno_dbg_check(const char *tag) { (void)tag; }
unsigned long long uno_dbg_uptime_ms(void) { return q8b_ms(); }

/* guard / pet / safe: on x86 this is a debug watchdog interrupt. Here the
 * firmware watchdog does the same job, so the switch is real: once armed, only
 * a URC command pushes the deadline back, and native.c's routine petting
 * stops. */
static unsigned g_guard_s;
static void wd(unsigned seconds)
{
    EFI_SYSTEM_TABLE *st = (EFI_SYSTEM_TABLE *)uno_pc64_st();
    st->BootServices->SetWatchdogTimer(seconds, 0x1D06, 0, 0);
}
int q8b_guard_on(void) { return g_guard_s != 0; }
void uno_dbg_guard_arm(unsigned ms) { g_guard_s = (ms + 999) / 1000; if (g_guard_s) wd(g_guard_s); }
void uno_dbg_guard_pet(void)        { if (g_guard_s) wd(g_guard_s); }
void uno_dbg_guard_clear(void)      { if (g_guard_s) { g_guard_s = 0; wd(240); } }
int  uno_dbg_guard_armed(void)      { return g_guard_s != 0; }

int uno_dbg_win_stat(int i, const char **title, unsigned long long *cyc, unsigned long *max_us)
{ (void)i; (void)title; (void)cyc; (void)max_us; return 0; }
unsigned long      uno_dbg_frames(void)     { return 0; }
unsigned long      uno_dbg_win_calls(int i) { (void)i; return 0; }
unsigned long long uno_dbg_tsc_per_ms(void) { return 0; }
void pc64_netlog_sink_ensure(void) { }

/* no 16550 on this board: the serial transport never comes up */
void uart_init(unsigned base, unsigned baud) { (void)base; (void)baud; }
int  uart_write(const char *buf, int n) { (void)buf; (void)n; return 0; }
int  uart_read(unsigned char *buf, int cap) { (void)buf; (void)cap; return 0; }

/* ---- URC.CFG ------------------------------------------------------------------
 * `key` or `key=value`, one per line, '#' starts a comment line. */
static char g_cfg[512];
static void cfg_load(void)
{
    static int done;
    long n;
    int v;
    if (done) return;
    done = 1;
    v = boot_vol();
    if (v < 0) return;
    n = uno_fs_read(v, "URC.CFG", (unsigned char *)g_cfg, (long)sizeof g_cfg - 1);
    g_cfg[n > 0 ? n : 0] = 0;
}
static const char *cfg_find(const char *key)      /* the text after the key, or 0 */
{
    const char *p;
    size_t k = strlen(key);
    cfg_load();
    for (p = g_cfg; *p; ) {
        while (*p == ' ' || *p == '\t') p++;
        if (!strncmp(p, key, k) && (p[k] == '=' || (unsigned char)p[k] <= ' ')) return p + k;
        while (*p && *p != '\n') p++;
        if (*p) p++;
    }
    return 0;
}
int pc64_stress_cfg_flag(const char *key) { return cfg_find(key) != 0; }
int pc64_stress_cfg_value(const char *key, char *buf, int cap)
{
    const char *p = cfg_find(key);
    int n = 0;
    if (!buf || cap <= 0) return 0;
    if (p && *p == '=')
        for (p++; (unsigned char)*p > ' ' && n < cap - 1; p++) buf[n++] = *p;
    buf[n] = 0;
    return n;
}

/* ---- opening the channel ------------------------------------------------------ */
static int g_netboot;                 /* the shell has started the network */
void q8b_net_started(void) { g_netboot = 1; }

void q8b_urc_tick(void)
{
    static int up;
    const unsigned char *ip;
    if (up || !g_netboot) return;
    if (!net_dhcp_done()) { pc64_net_up(); return; }    /* cable or lease came late */
    up = 1;
    ip = net_ip();
    q8b_log("net: address %d.%d.%d.%d", ip[0], ip[1], ip[2], ip[3]);
    { const char *e = tls_entropy_name();      /* "rdrand" = its hardware source */
                  q8b_log("entropy: %s", strcmp(e, "rdrand") ? e : "firmware RNG protocol"); }
    unoauto_remote_boot();
    q8b_log(unoauto_gate_armed() ? "urc: listening on port 5099"
                                 : "urc: closed (no 6-character urc-auth in URC.CFG)");
    q8b_log_save();
}
