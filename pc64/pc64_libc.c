#include <stdarg.h>
#include <stdint.h>
/* ===========================================================================
 * UnoDOS/pc64 - freestanding mini-libc.
 *
 * The portable core (unodos.c + mac_compat.c + the 11 app modules) uses a
 * deliberately tiny libc surface: the mem- and str- functions plus
 * malloc/free/realloc behind NewPtr/DisposePtr and the RAM-disk buffers.
 * On a UEFI bare-metal build there
 * is no C runtime at all (-ffreestanding -nostdlib), so this file IS the libc.
 *
 * The allocator is a first-fit free-list over one static arena in .bss - the
 * same shape as the x86 kernel's heap (API 7/8, first-fit) and, like the rest
 * of the port, deliberately boring: UnoDOS allocates a few KB per open window
 * and the RAM-disk file buffers, nothing else.
 * ===========================================================================
 */
#include <stddef.h>

/* ---- mem* / str* (gcc also emits calls to these for struct copies) ------ */
typedef unsigned long long uword;   /* 64-bit word for bulk copies/fills */

void *memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    /* copy 8 bytes at a time once the pointers are word-aligned and in the same
       phase - the desktop background blit and per-frame scene restore move
       megabytes, so a byte-at-a-time loop was a real cost. */
    if ((((size_t)d ^ (size_t)s) & 7u) == 0) {
        while (n && ((size_t)d & 7u)) { *d++ = *s++; n--; }
        while (n >= 8) { *(uword *)d = *(const uword *)s; d += 8; s += 8; n -= 8; }
    }
    while (n--) *d++ = *s++;
    return dst;
}

void *memmove(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if (d < s) { while (n--) *d++ = *s++; }
    else { d += n; s += n; while (n--) *--d = *--s; }
    return dst;
}

void *memset(void *dst, int c, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    unsigned char b = (unsigned char)c;
    uword w = (uword)b;
    w |= w << 8; w |= w << 16; w |= w << 32;
    while (n && ((size_t)d & 7u)) { *d++ = b; n--; }
    while (n >= 8) { *(uword *)d = w; d += 8; n -= 8; }
    while (n--) *d++ = b;
    return dst;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const unsigned char *p = (const unsigned char *)a;
    const unsigned char *q = (const unsigned char *)b;
    while (n--) { if (*p != *q) return (int)*p - (int)*q; p++; q++; }
    return 0;
}

size_t strlen(const char *s)
{
    const char *p = s;
    while (*p) p++;
    return (size_t)(p - s);
}

char *strcpy(char *dst, const char *src)
{
    char *d = dst;
    while ((*d++ = *src++) != 0) ;
    return dst;
}

char *strncpy(char *dst, const char *src, size_t n)
{
    char *d = dst;
    while (n && *src) { *d++ = *src++; n--; }
    while (n--) *d++ = 0;
    return dst;
}

char *strcat(char *dst, const char *src)
{
    char *d = dst + strlen(dst);
    while ((*d++ = *src++) != 0) ;
    return dst;
}

int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n)
{
    while (n && *a && *a == *b) { a++; b++; n--; }
    if (!n) return 0;
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

char *strchr(const char *s, int c)
{
    for (;; s++) {
        if (*s == (char)c) return (char *)s;
        if (!*s) return 0;
    }
}

int abs(int v) { return v < 0 ? -v : v; }

/* ---- first-fit free-list allocator over a static arena ------------------ */
#define HEAP_BYTES (32u * 1024u * 1024u)   /* Studio's compile arena + editor
                                              buffers live here; QEMU runs
                                              -m 256 so 32 MB of .bss is cheap */

typedef struct Blk {
    size_t       size;              /* payload bytes */
    int          used;
    struct Blk  *next;
} Blk;

static unsigned char gHeap[HEAP_BYTES] __attribute__((aligned(16)));
static Blk *gHead = 0;

/* More room than the fixed arena (the Mammoth port plan, 4.9): the platform
 * hands the heap extra regions at boot, sized from what the machine has
 * (uefi_main.c heap_reserve). Each becomes one free block in the
 * address-ordered list, so first-fit and coalescing work unchanged; blocks
 * never merge ACROSS regions because they are not adjacent. */
#define HEAP_REGIONS 4
static struct { unsigned char *base; size_t bytes; } gRegion[HEAP_REGIONS + 1];
static int gNRegion;

#define ALIGN16(n) (((n) + 15u) & ~(size_t)15u)
#define HDR        ALIGN16(sizeof(Blk))

static void heap_init(void)
{
    gHead = (Blk *)gHeap;
    gHead->size = HEAP_BYTES - HDR;
    gHead->used = 0;
    gHead->next = 0;
    gRegion[0].base = gHeap; gRegion[0].bytes = HEAP_BYTES; gNRegion = 1;
}

static int heap_owns(const void *p)
{
    int i;
    for (i = 0; i < gNRegion; i++)
        if ((const unsigned char *)p >= gRegion[i].base &&
            (const unsigned char *)p < gRegion[i].base + gRegion[i].bytes) return 1;
    return 0;
}

/* give the heap [base, base+bytes); 1 = taken */
int uno_heap_add_region(void *base, size_t bytes)
{
    Blk *nb, **pp;
    unsigned char *b = (unsigned char *)(((size_t)base + 15u) & ~(size_t)15u);
    if (!gHead) heap_init();
    if (gNRegion > HEAP_REGIONS || !base) return 0;
    bytes -= (size_t)(b - (unsigned char *)base);
    bytes &= ~(size_t)15u;
    if (bytes < HDR + 4096) return 0;
    nb = (Blk *)b;
    nb->size = bytes - HDR; nb->used = 0;
    for (pp = &gHead; *pp && (unsigned char *)*pp < b; pp = &(*pp)->next) ;
    nb->next = *pp; *pp = nb;
    gRegion[gNRegion].base = b; gRegion[gNRegion].bytes = bytes; gNRegion++;
    return 1;
}

/* bytes free in the heap right now, and the largest single block: what a
 * module sizes its budgets from (exported) */
unsigned long long uno_mem_free_bytes(void)
{
    Blk *b; unsigned long long f = 0;
    if (!gHead) heap_init();
    for (b = gHead; b; b = b->next) if (!b->used) f += b->size;
    return f;
}
unsigned long long uno_mem_largest_free(void)
{
    Blk *b; unsigned long long l = 0;
    if (!gHead) heap_init();
    for (b = gHead; b; b = b->next) if (!b->used && b->size > l) l = b->size;
    return l;
}

#ifdef UNO_DEBUG
#include "uno_debug.h"
#include "unoauto.h"
/* debug build: walkable heap stats for the HUD + crash reports, and the
 * fail-every-Nth-malloc OOM injection the stress driver drives */
void uno_heap_stats(unsigned long *used, unsigned long *free_,
                    unsigned long *largest)
{
    Blk *b;
    unsigned long u = 0, f = 0, l = 0;
    for (b = gHead; b; b = b->next) {
        if (b->used) u += (unsigned long)b->size;
        else { f += (unsigned long)b->size;
               if (b->size > l) l = (unsigned long)b->size; }
    }
    if (used) *used = u;
    if (free_) *free_ = f;
    if (largest) *largest = l;
}
#else
void uno_heap_stats(unsigned long *used, unsigned long *free_,
                    unsigned long *largest)
{ if (used) *used = 0; if (free_) *free_ = 0; if (largest) *largest = 0; }
#endif

void *malloc(size_t n)
{
    Blk *b;
    if (!gHead) heap_init();
#ifdef UNO_DEBUG
    /* unoautomate tap: a hook on "libc.malloc" can trace every allocation or
     * force this one to fail (scriptable OOM). Guarded so a hook fn that
     * allocates cannot recurse into its own fire. */
    { static int in_hook;
      if (!in_hook) {
          UnoAutoAllocEv ev; ev.size = (unsigned long)n; ev.fail = 0;
          in_hook = 1; unoauto_hook_fire("libc.malloc", &ev); in_hook = 0;
          if (ev.fail) {
              uno_dbg_log("hook-inject: malloc(%lu) forced to fail", (unsigned long)n);
              return 0;
          }
      } }
    if (uno_dbg_oom_tick()) {
        uno_dbg_log("oom-inject: malloc(%lu) forced to fail", (unsigned long)n);
        return 0;
    }
#endif
    if (n == 0) n = 1;
    n = ALIGN16(n);
    for (b = gHead; b; b = b->next) {
        if (b->used || b->size < n) continue;
        if (b->size >= n + HDR + 16) {          /* split the tail off */
            Blk *t = (Blk *)((unsigned char *)b + HDR + n);
            t->size = b->size - n - HDR;
            t->used = 0;
            t->next = b->next;
            b->size = n;
            b->next = t;
        }
        b->used = 1;
        return (unsigned char *)b + HDR;
    }
    return 0;
}

void free(void *p)
{
    Blk *b, *w;
    if (!p) return;
    b = (Blk *)((unsigned char *)p - HDR);
    /* reject pointers that aren't inside the arena, and double-frees, rather
       than corrupting block metadata. */
    if (!heap_owns(b))
        return;
    if (!b->used) return;
    b->used = 0;
    /* coalesce ALL adjacent free runs. The free list stays address-ordered, so
       a single forward sweep merges both the just-freed block with its
       successor AND its predecessor with it (backward coalescing) - the old
       forward-only merge left long-run fragmentation. */
    for (w = gHead; w; w = w->next) {
        while (w->next && !w->used && !w->next->used &&
               (unsigned char *)w + HDR + w->size == (unsigned char *)w->next) {
            w->size += HDR + w->next->size;
            w->next = w->next->next;
        }
    }
}

void *realloc(void *p, size_t n)
{
    Blk *b;
    void *np;
    if (!p) return malloc(n);
    if (n == 0) { free(p); return 0; }
    b = (Blk *)((unsigned char *)p - HDR);
    if (b->size >= n) return p;
    np = malloc(n);
    if (!np) return 0;
    memcpy(np, p, b->size);
    free(p);
    return np;
}

void *calloc(size_t nm, size_t sz)
{
    size_t n;
    void *p;
    if (sz && nm > (size_t)-1 / sz) return 0;   /* multiply would overflow */
    n = nm * sz;
    p = malloc(n);
    if (p) memset(p, 0, n);
    return p;
}

/* gcc emits a stack probe call for frames > 4KB on windows targets; the UEFI
   stack (128KB, fully committed by the firmware) needs no guard-page touch,
   so a plain ret - which clobbers nothing - satisfies the reference. The
   symbol (and the mnemonic) are x86-only: clang on aarch64-w64-mingw32 emits
   calls to __chkstk instead, which the ARM platform layer provides
   (cosmo64/cpu.s), so this block must not assemble there. */
#if defined(__x86_64__)
__asm__(
    ".globl ___chkstk_ms\n"
    "___chkstk_ms:\n"
    "    ret\n"
);
#endif

/* ===========================================================================
 * Extended libc for the MicroPython port (PYRT.UNO): number parsers, a few
 * string helpers, and a compact snprintf/vsnprintf.  Shared with C apps.
 * ======================================================================== */
long long llabs(long long v) { return v < 0 ? -v : v; }
/* abort(): from a loaded module it is a MODULE failure - the shell closes
 * that app and the machine carries on; from the kernel it is what it always
 * was, a panic (debug) or a halt (production). uno_mod_fail_at tells the two
 * apart by the caller's address (pc64_modload.c, uno_modfail.h). */
void uno_mod_fail_at(const void *ra, const char *why) __attribute__((noreturn));
__attribute__((noinline)) void abort(void)
{
    uno_mod_fail_at(__builtin_return_address(0), "abort() called");
}

char *strrchr(const char *s, int c)
{ const char *last = 0; do { if (*s == (char)c) last = s; } while (*s++); return (char *)last; }

char *strstr(const char *hay, const char *needle)
{
    if (!*needle) return (char *)hay;
    for (; *hay; hay++) {
        const char *h = hay, *n = needle;
        while (*h && *n && *h == *n) { h++; n++; }
        if (!*n) return (char *)hay;
    }
    return 0;
}
void *memchr(const void *s, int c, size_t n)
{ const unsigned char *p = s; while (n--) { if (*p == (unsigned char)c) return (void *)p; p++; } return 0; }
size_t strspn(const char *s, const char *set)
{ size_t n = 0; for (; s[n]; n++) { const char *t = set; while (*t && *t != s[n]) t++; if (!*t) break; } return n; }

static int dval(int c)
{ if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'z') return c - 'a' + 10;
  if (c >= 'A' && c <= 'Z') return c - 'A' + 10; return 99; }

unsigned long long strtoull(const char *s, char **end, int base)
{
    unsigned long long v = 0; int d;
    while (*s == ' ' || (*s >= 9 && *s <= 13)) s++;
    if (*s == '+') s++;
    if ((base == 0 || base == 16) && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { s += 2; base = 16; }
    else if (base == 0 && s[0] == '0') { base = 8; }
    else if (base == 0) base = 10;
    while ((d = dval((unsigned char)*s)) < base) { v = v * (unsigned)base + (unsigned)d; s++; }
    if (end) *end = (char *)s;
    return v;
}
long long strtoll(const char *s, char **end, int base)
{
    int neg = 0;
    while (*s == ' ' || (*s >= 9 && *s <= 13)) s++;
    if (*s == '-') { neg = 1; s++; } else if (*s == '+') s++;
    { unsigned long long v = strtoull(s, end, base); return neg ? -(long long)v : (long long)v; }
}
long strtol(const char *s, char **end, int base) { return (long)strtoll(s, end, base); }
unsigned long strtoul(const char *s, char **end, int base) { return (unsigned long)strtoull(s, end, base); }
int atoi(const char *s) { return (int)strtoll(s, 0, 10); }

/* simple insertion+quicksort hybrid; MicroPython's own sort is internal, this
   is only for stray libc qsort references */
void qsort(void *base, size_t n, size_t sz, int (*cmp)(const void *, const void *))
{
    char *a = base, tmp;
    size_t i, j, k;
    for (i = 1; i < n; i++)
        for (j = i; j > 0 && cmp(a + j * sz, a + (j - 1) * sz) < 0; j--)
            for (k = 0; k < sz; k++) { tmp = a[j*sz+k]; a[j*sz+k] = a[(j-1)*sz+k]; a[(j-1)*sz+k] = tmp; }
}

/* ---- %f / %e / %g for vsnprintf ---------------------------------------------
 * Added 2026-11-27 (C++ modules: std::to_string(double) is "%f"). Not a
 * correctly-rounded dtoa: digits come from 64-bit integer arithmetic on the
 * value scaled by an exact power of ten, which is right to the last printed
 * digit for every precision up to 15 significant digits, and close beyond. */
static double p10(int n)               /* 10^n, n >= 0; exact up to 10^22 */
{
    double r = 1.0, b = 10.0;
    while (n) { if (n & 1) r *= b; b *= b; n >>= 1; }
    return r;
}

/* the decimal exponent of a finite v > 0: 10^e <= v < 10^(e+1) */
static int dexp10(double v)
{
    int e = 0;
    if (v >= 1.0) { while (v >= 1e16) { v /= 1e16; e += 16; } while (v >= 10.0) { v /= 10.0; e++; } }
    else          { while (v < 1e-16) { v *= 1e16; e -= 16; } while (v < 1.0) { v *= 10.0; e--; } }
    return e;
}

/* fixed: v >= 0 with `prec` fraction digits into o; returns the length */
static int fmt_fixed(char *o, double v, int prec)
{
    char ib[40]; int in = 0, n = 0, i;
    unsigned long long ip, fp, scale;
    if (prec > 17) prec = 17;
    if (v >= 1e18) {                    /* integer digits beyond 64 bits    */
        int e = dexp10(v), k;
        double m = v / p10(e - 17);     /* 18 significant digits             */
        unsigned long long d = (unsigned long long)(m + 0.5);
        char t[24]; int tn = 0;
        while (d) { t[tn++] = (char)('0' + d % 10); d /= 10; }
        for (k = tn - 1; k >= 0; k--) o[n++] = t[k];
        for (k = 0; k < e - 17; k++) o[n++] = '0';
        if (prec) { o[n++] = '.'; for (k = 0; k < prec; k++) o[n++] = '0'; }
        return n;
    }
    scale = (unsigned long long)p10(prec);
    ip = (unsigned long long)v;
    fp = (unsigned long long)((v - (double)ip) * (double)scale + 0.5);
    if (fp >= scale) { ip++; fp -= scale; }
    if (!ip) ib[in++] = '0';
    while (ip) { ib[in++] = (char)('0' + ip % 10); ip /= 10; }
    for (i = in - 1; i >= 0; i--) o[n++] = ib[i];
    if (prec) {
        o[n++] = '.';
        for (i = prec - 1; i >= 0; i--) { o[n + i] = (char)('0' + fp % 10); fp /= 10; }
        n += prec;
    }
    return n;
}

/* exponent form: v >= 0, `prec` digits after the point */
static int fmt_expo(char *o, double v, int prec, int upper)
{
    int e = v > 0 ? dexp10(v) : 0, n, k;
    double m = v > 0 ? (e >= 0 ? v / p10(e) : v * p10(-e)) : 0.0;
    char t[48];
    n = fmt_fixed(t, m, prec);
    if (t[0] == '1' && t[1] == '0') {   /* rounding carried: 9.99 -> 10.0   */
        e++;
        m = e >= 0 ? v / p10(e) : v * p10(-e);
        n = fmt_fixed(t, m, prec);
    }
    for (k = 0; k < n; k++) o[k] = t[k];
    o[n++] = upper ? 'E' : 'e';
    o[n++] = e < 0 ? '-' : '+';
    if (e < 0) e = -e;
    if (e >= 100) { o[n++] = (char)('0' + e / 100); e %= 100; }
    o[n++] = (char)('0' + e / 10);
    o[n++] = (char)('0' + e % 10);
    return n;
}

/* one conversion: returns the length written to o (o holds 400 bytes) */
static int fmt_double(char *o, double v, char conv, int prec, int alt)
{
    int n = 0, upper = conv == 'E' || conv == 'G' || conv == 'F';
    if (v != v) { const char *s = upper ? "NAN" : "nan"; while (*s) o[n++] = *s++; return n; }
    if (v < 0 || (v == 0 && 1.0 / v < 0)) { o[n++] = '-'; v = -v; }
    if (v > 1.7976931348623157e308) { const char *s = upper ? "INF" : "inf"; while (*s) o[n++] = *s++; return n; }
    if (prec < 0) prec = 6;
    if (conv == 'f' || conv == 'F') return n + fmt_fixed(o + n, v, prec);
    if (conv == 'e' || conv == 'E') return n + fmt_expo(o + n, v, prec, upper);
    {   /* %g: the shorter of the two at `prec` significant digits */
        int P = prec ? prec : 1, X, k, m;
        char t[48];
        m = fmt_expo(t, v, P - 1, 0);         /* X after rounding            */
        for (k = 0; k < m && t[k] != 'e'; k++) ;
        X = (t[k + 2] - '0') * 10 + (t[k + 3] - '0');
        if (k + 4 < m) X = X * 10 + (t[k + 4] - '0');
        if (t[k + 1] == '-') X = -X;
        if (P > X && X >= -4) m = fmt_fixed(t, v, P - 1 - X);
        else m = fmt_expo(t, v, P - 1, upper);
        if (!alt) {                           /* strip trailing zeros        */
            int dot = -1, end, ex = m;
            for (k = 0; k < m; k++) { if (t[k] == '.') dot = k; if (t[k] == 'e' || t[k] == 'E') { ex = k; break; } }
            if (dot >= 0) {
                end = ex;
                while (end > dot + 1 && t[end - 1] == '0') end--;
                if (end == dot + 1) end = dot;
                for (k = 0; k < m - ex; k++) t[end + k] = t[ex + k];
                m = end + (m - ex);
            }
        }
        for (k = 0; k < m; k++) o[n++] = t[k];
        return n;
    }
}

/* ---- compact vsnprintf: %d/i/u/x/X/o/c/s/p/%, %f/%e/%g, l/ll/z length,
   width, precision, 0/-/+ flags. (Until 2026-11-27 a float printed "<flt>".) */
static int u64_str(unsigned long long v, int base, int upper, char *out)
{
    char t[24]; int n = 0, i; const char *dig = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    if (!v) t[n++] = '0';
    while (v) { t[n++] = dig[v % (unsigned)base]; v /= (unsigned)base; }
    for (i = 0; i < n; i++) out[i] = t[n - 1 - i];
    return n;
}
int vsnprintf(char *buf, size_t cap, const char *fmt, va_list ap)
{
    size_t o = 0;
    /* Evaluate `ch` EXACTLY ONCE, before the space check - callers pass a
     * side-effecting argument (PUT(*s++)), and gating the whole statement on
     * "o+1<cap" used to skip the s++ once the buffer filled, so a TRUNCATED
     * "%s" spun `while(*s)` forever on the same byte (the S-LIBC-06 hang). */
    #define PUT(ch) do { char c_ = (char)(ch); if (o + 1 < cap) buf[o] = c_; o++; } while (0)
    for (; *fmt; fmt++) {
        if (*fmt != '%') { PUT(*fmt); continue; }
        fmt++;
        { int left = 0, zero = 0, plus = 0, alt = 0, width = 0, prec = -1, lng = 0, i, neg = 0; char nb[24]; int nn;
          unsigned long long uv; long long sv;
          while (*fmt=='-'||*fmt=='0'||*fmt=='+'||*fmt==' '||*fmt=='#') {
              if (*fmt=='-') left=1; else if (*fmt=='0') zero=1; else if (*fmt=='+') plus=1; else if (*fmt=='#') alt=1; fmt++; }
          /* `*` width consumes an int arg; a negative width means left-align. */
          if (*fmt=='*') { fmt++; width = va_arg(ap,int); if (width < 0) { left = 1; width = -width; } }
          else while (*fmt >= '0' && *fmt <= '9') width = width*10 + (*fmt++ - '0');
          /* `.` precision: `.*` consumes an int arg (negative == omitted). Applied
           * to %s below (clamp printed length); still ignored for integer conv. */
          if (*fmt=='.') { fmt++;
              if (*fmt=='*') { fmt++; prec = va_arg(ap,int); if (prec < 0) prec = -1; }
              else { prec = 0; while (*fmt>='0'&&*fmt<='9') prec = prec*10 + (*fmt++ - '0'); } }
          while (*fmt=='l'||*fmt=='z'||*fmt=='h'||*fmt=='j'||*fmt=='t') { if (*fmt=='l') lng++; if (*fmt=='z'||*fmt=='j'||*fmt=='t') lng=2; fmt++; }
          switch (*fmt) {
          case 'd': case 'i':
              sv = lng>=2 ? va_arg(ap,long long) : (long long)va_arg(ap,int);
              if (sv < 0) { neg = 1; uv = (unsigned long long)(-sv); } else uv = (unsigned long long)sv;
              nn = u64_str(uv,10,0,nb); goto emit_num;
          case 'u': uv = lng>=2 ? va_arg(ap,unsigned long long) : (unsigned long long)va_arg(ap,unsigned); nn=u64_str(uv,10,0,nb); goto emit_num;
          case 'x': uv = lng>=2 ? va_arg(ap,unsigned long long) : (unsigned long long)va_arg(ap,unsigned); nn=u64_str(uv,16,0,nb); goto emit_num;
          case 'X': uv = lng>=2 ? va_arg(ap,unsigned long long) : (unsigned long long)va_arg(ap,unsigned); nn=u64_str(uv,16,1,nb); goto emit_num;
          case 'o': uv = lng>=2 ? va_arg(ap,unsigned long long) : (unsigned long long)va_arg(ap,unsigned); nn=u64_str(uv,8,0,nb); goto emit_num;
          case 'p': PUT('0'); PUT('x'); uv=(unsigned long long)(uintptr_t)va_arg(ap,void*); nn=u64_str(uv,16,0,nb); for(i=0;i<nn;i++) PUT(nb[i]); break;
          case 'c': PUT((char)va_arg(ap,int)); break;
          case 's': { const char *s = va_arg(ap,const char*); int pad; if(!s) s="(null)";
                      { int sl=0; while(s[sl]) sl++;
                        if (prec >= 0 && sl > prec) sl = prec;   /* clamp to precision */
                        pad=width-sl;
                        if(!left) while(pad-->0) PUT(' ');
                        { int j; for(j=0;j<sl;j++) PUT(s[j]); }
                        if(left) while(pad-->0) PUT(' '); } } break;
          case 'f': case 'F': case 'g': case 'G': case 'e': case 'E': {
              char fb[400]; int fl = fmt_double(fb, va_arg(ap,double), *fmt, prec, alt), pad, j = 0;
              if (plus && fb[0] != '-') { for (j = fl; j > 0; j--) fb[j] = fb[j-1]; fb[0] = '+'; fl++; j = 0; }
              pad = width - fl;
              if (!left && !zero) while (pad-- > 0) PUT(' ');
              if (fb[0] == '-' || fb[0] == '+') PUT(fb[j++]);
              if (!left && zero) while (pad-- > 0) PUT('0');
              for (; j < fl; j++) PUT(fb[j]);
              if (left) while (pad-- > 0) PUT(' ');
          } break;
          case '%': PUT('%'); break;
          default: PUT('%'); if (*fmt) PUT(*fmt); break;
          }
          continue;
          emit_num:
          { int total = nn + (neg||plus?1:0), pad = width - total;
            if (!left && !zero) while (pad-- > 0) PUT(' ');
            if (neg) PUT('-'); else if (plus) PUT('+');
            if (!left && zero) while (pad-- > 0) PUT('0');
            for (i = 0; i < nn; i++) PUT(nb[i]);
            if (left) while (pad-- > 0) PUT(' '); }
        }
    }
    if (cap) buf[o < cap ? o : cap - 1] = 0;
    #undef PUT
    return (int)o;
}
int snprintf(char *buf, size_t n, const char *fmt, ...)
{ va_list ap; int r; va_start(ap,fmt); r = vsnprintf(buf,n,fmt,ap); va_end(ap); return r; }
int printf(const char *fmt, ...) { (void)fmt; return 0; }   /* no stdout stream here */

/* ===========================================================================
 * The rest of the C library a module may want (pc64/MODULES.md, the Mammoth
 * port plan 4.6). Added 2026-11-27 for C++ modules, whose standard library
 * names these, but every one is ordinary C a C module can import too. Exported
 * from pc64_modload.c's kExports like the functions above.
 * ======================================================================== */

/* ---- ctype, as real functions ----------------------------------------------
 * include/ctype.h gives kernel code inline versions; a module compiled against
 * another C library's headers calls these by name. "C" locale only. */
int isalnum(int c)  { return (c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z'); }
int isalpha(int c)  { return (c | 32) >= 'a' && (c | 32) <= 'z'; }
int isdigit(int c)  { return c >= '0' && c <= '9'; }
int isxdigit(int c) { return isdigit(c) || ((c | 32) >= 'a' && (c | 32) <= 'f'); }
int isspace(int c)  { return c == ' ' || (c >= 9 && c <= 13); }
int isupper(int c)  { return c >= 'A' && c <= 'Z'; }
int islower(int c)  { return c >= 'a' && c <= 'z'; }
int isprint(int c)  { return c >= 32 && c < 127; }
int isgraph(int c)  { return c > 32 && c < 127; }
int iscntrl(int c)  { return (c >= 0 && c < 32) || c == 127; }
int ispunct(int c)  { return isgraph(c) && !isalnum(c); }
int isblank(int c)  { return c == ' ' || c == '\t'; }
int tolower(int c)  { return isupper(c) ? c + 32 : c; }
int toupper(int c)  { return islower(c) ? c - 32 : c; }

/* ---- wide characters (UTF-16 code units, wchar_t is 16 bits here) ----------
 * Case mapping covers the scripts the system fonts can draw: Latin-1, Latin
 * Extended-A, Greek and Cyrillic, plus the fullwidth Latin letters. Outside
 * them a character is its own case. Classification follows the same ranges;
 * every other letter-like code point counts as alphabetic, which is the safe
 * answer for an editor's word boundaries. */
typedef unsigned short wch;

static int wc_upper_of(int c, int *low)   /* 1 if c is upper case; *low = lower */
{
    if (c >= 'A' && c <= 'Z') { *low = c + 32; return 1; }
    if ((c >= 0xC0 && c <= 0xDE && c != 0xD7)) { *low = c + 32; return 1; }
    if (c >= 0x100 && c <= 0x137 && !(c & 1)) { *low = c + 1; return 1; }
    if (c >= 0x139 && c <= 0x148 && (c & 1)) { *low = c + 1; return 1; }
    if (c >= 0x14A && c <= 0x177 && !(c & 1)) { *low = c + 1; return 1; }
    if (c == 0x178) { *low = 0xFF; return 1; }
    if (c >= 0x179 && c <= 0x17E && (c & 1)) { *low = c + 1; return 1; }
    if (c == 0x386) { *low = 0x3AC; return 1; }
    if (c >= 0x388 && c <= 0x38A) { *low = c + 37; return 1; }
    if (c == 0x38C) { *low = 0x3CC; return 1; }
    if (c == 0x38E || c == 0x38F) { *low = c + 63; return 1; }
    if (c >= 0x391 && c <= 0x3AB && c != 0x3A2) { *low = c + 32; return 1; }
    if (c >= 0x400 && c <= 0x40F) { *low = c + 80; return 1; }
    if (c >= 0x410 && c <= 0x42F) { *low = c + 32; return 1; }
    if (c >= 0x460 && c <= 0x481 && !(c & 1)) { *low = c + 1; return 1; }
    if (c >= 0x48A && c <= 0x4BF && !(c & 1)) { *low = c + 1; return 1; }
    if (c >= 0x4D0 && c <= 0x52F && !(c & 1)) { *low = c + 1; return 1; }
    if (c >= 0xFF21 && c <= 0xFF3A) { *low = c + 32; return 1; }
    return 0;
}

static int wc_lower_of(int c, int *up)    /* 1 if c is lower case; *up = upper */
{
    if (c >= 'a' && c <= 'z') { *up = c - 32; return 1; }
    if (c >= 0xE0 && c <= 0xFE && c != 0xF7) { *up = c - 32; return 1; }
    if (c == 0xFF) { *up = 0x178; return 1; }
    if (c == 0xB5) { *up = 0x39C; return 1; }
    if (c >= 0x101 && c <= 0x137 && (c & 1)) { *up = c - 1; return 1; }
    if (c >= 0x13A && c <= 0x148 && !(c & 1)) { *up = c - 1; return 1; }
    if (c >= 0x14B && c <= 0x177 && (c & 1)) { *up = c - 1; return 1; }
    if (c >= 0x17A && c <= 0x17E && !(c & 1)) { *up = c - 1; return 1; }
    if (c == 0x3AC) { *up = 0x386; return 1; }
    if (c >= 0x3AD && c <= 0x3AF) { *up = c - 37; return 1; }
    if (c == 0x3CC) { *up = 0x38C; return 1; }
    if (c == 0x3CD || c == 0x3CE) { *up = c - 63; return 1; }
    if (c == 0x3C2) { *up = 0x3A3; return 1; }                   /* final sigma */
    if (c >= 0x3B1 && c <= 0x3CB) { *up = c - 32; return 1; }
    if (c >= 0x430 && c <= 0x44F) { *up = c - 32; return 1; }
    if (c >= 0x450 && c <= 0x45F) { *up = c - 80; return 1; }
    if (c >= 0x461 && c <= 0x481 && (c & 1)) { *up = c - 1; return 1; }
    if (c >= 0x48B && c <= 0x4BF && (c & 1)) { *up = c - 1; return 1; }
    if (c >= 0x4D1 && c <= 0x52F && (c & 1)) { *up = c - 1; return 1; }
    if (c >= 0xFF41 && c <= 0xFF5A) { *up = c - 32; return 1; }
    if (c == 0xDF) { *up = 0xDF; return 1; }       /* sharp s: lower, no single upper */
    return 0;
}

wch towlower(wch c) { int r; return wc_upper_of(c, &r) ? (wch)r : c; }
wch towupper(wch c) { int r; return (wc_lower_of(c, &r) && r != c) ? (wch)r : c; }
int iswupper(wch c) { int r; return wc_upper_of(c, &r); }
int iswlower(wch c) { int r; return wc_lower_of(c, &r); }
int iswdigit(wch c) { return c >= '0' && c <= '9'; }
int iswxdigit(wch c) { return c < 128 && isxdigit(c); }
int iswspace(wch c)
{
    return c == ' ' || (c >= 9 && c <= 13) || c == 0x85 || c == 0xA0 || c == 0x1680 ||
           (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 ||
           c == 0x202F || c == 0x205F || c == 0x3000;
}
int iswalpha(wch c)
{
    int r;
    if (c < 128) return isalpha(c);
    if (wc_upper_of(c, &r) || wc_lower_of(c, &r)) return 1;
    if (c == 0xAA || c == 0xBA) return 1;
    if (c < 0xC0 || c == 0xD7 || c == 0xF7) return 0;
    if (c >= 0x2000 && c <= 0x2BFF) return 0;      /* punctuation, symbols   */
    if (c >= 0x3000 && c <= 0x303F) return 0;      /* CJK punctuation        */
    if (c >= 0xFF00 && c <= 0xFF20) return 0;      /* fullwidth punctuation  */
    if (c >= 0xD800 && c <= 0xDFFF) return 0;      /* surrogates             */
    return 1;
}
int iswalnum(wch c) { return iswalpha(c) || iswdigit(c); }
int iswpunct(wch c)
{
    if (c < 128) return ispunct(c);
    return !iswalnum(c) && !iswspace(c) && c >= 0xA1;
}
int iswprint(wch c) { return c >= 32 && c != 127 && !(c >= 0x80 && c < 0xA0); }
int iswcntrl(wch c) { return c < 32 || (c >= 127 && c < 0xA0); }
int iswgraph(wch c) { return iswprint(c) && !iswspace(c); }
int iswblank(wch c) { return c == ' ' || c == '\t' || c == 0x3000 || c == 0xA0; }

size_t wcslen(const wch *s) { const wch *p = s; while (*p) p++; return (size_t)(p - s); }
int wcscmp(const wch *a, const wch *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (int)*a - (int)*b;
}
int wcsncmp(const wch *a, const wch *b, size_t n)
{
    while (n && *a && *a == *b) { a++; b++; n--; }
    return n ? (int)*a - (int)*b : 0;
}
wch *wcschr(const wch *s, wch c)
{
    for (;; s++) { if (*s == c) return (wch *)s; if (!*s) return 0; }
}
wch *wmemcpy(wch *d, const wch *s, size_t n)  { return (wch *)memcpy(d, s, n * 2); }
wch *wmemmove(wch *d, const wch *s, size_t n) { return (wch *)memmove(d, s, n * 2); }
wch *wmemset(wch *d, wch c, size_t n) { size_t i; for (i = 0; i < n; i++) d[i] = c; return d; }
int wmemcmp(const wch *a, const wch *b, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}
wch *wmemchr(const wch *s, wch c, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) if (s[i] == c) return (wch *)(s + i);
    return 0;
}

/* ---- strerror --------------------------------------------------------------
 * The MinGW/MSVC errno numbering, which is what a module built against those
 * headers will hand in. */
char *strerror(int e)
{
    switch (e) {
    case 0:   return (char *)"No error";
    case 1:   return (char *)"Operation not permitted";
    case 2:   return (char *)"No such file or directory";
    case 5:   return (char *)"Input/output error";
    case 9:   return (char *)"Bad file descriptor";
    case 11:  return (char *)"Resource temporarily unavailable";
    case 12:  return (char *)"Not enough memory";
    case 13:  return (char *)"Permission denied";
    case 16:  return (char *)"Resource busy";
    case 17:  return (char *)"File exists";
    case 20:  return (char *)"Not a directory";
    case 21:  return (char *)"Is a directory";
    case 22:  return (char *)"Invalid argument";
    case 27:  return (char *)"File too large";
    case 28:  return (char *)"No space left on device";
    case 30:  return (char *)"Read-only file system";
    case 34:  return (char *)"Result too large";
    case 36:  return (char *)"Resource deadlock avoided";
    case 38:  return (char *)"File name too long";
    case 40:  return (char *)"Function not implemented";
    case 41:  return (char *)"Directory not empty";
    case 138: return (char *)"Timed out";
    default:  return (char *)"Unknown error";
    }
}

/* ---- double-precision math --------------------------------------------------
 * The kernel already carries a double library (unojs's ujs_math.c, correctly
 * rounded where it matters, which JavaScript requires). These are its C names. */
double ujs_fabs(double), ujs_floor(double), ujs_ceil(double), ujs_fmod(double, double),
       ujs_sqrt(double), ujs_exp(double), ujs_log(double), ujs_pow(double, double),
       ujs_sin(double), ujs_cos(double), ujs_tan(double), ujs_atan(double),
       ujs_atan2(double, double), ujs_log10(double);

double fabs(double x)            { return ujs_fabs(x); }
double floor(double x)           { return ujs_floor(x); }
double ceil(double x)            { return ujs_ceil(x); }
double fmod(double x, double y)  { return ujs_fmod(x, y); }
double sqrt(double x)            { return ujs_sqrt(x); }
double exp(double x)             { return ujs_exp(x); }
double log(double x)             { return ujs_log(x); }
double log10(double x)           { return ujs_log10(x); }
double log2(double x)            { return ujs_log(x) * 1.4426950408889634074; }
double pow(double x, double y)   { return ujs_pow(x, y); }
double sin(double x)             { return ujs_sin(x); }
double cos(double x)             { return ujs_cos(x); }
double tan(double x)             { return ujs_tan(x); }
double atan(double x)            { return ujs_atan(x); }
double atan2(double y, double x) { return ujs_atan2(y, x); }
double asin(double x)            { return ujs_atan2(x, ujs_sqrt((1.0 - x) * (1.0 + x))); }
double acos(double x)            { return ujs_atan2(ujs_sqrt((1.0 - x) * (1.0 + x)), x); }
double trunc(double x)           { return x < 0 ? ujs_ceil(x) : ujs_floor(x); }
double round(double x)           { return x < 0 ? -ujs_floor(-x + 0.5) : ujs_floor(x + 0.5); }
double hypot(double x, double y) { return ujs_sqrt(x * x + y * y); }
double modf(double x, double *ip) { double t = trunc(x); *ip = t; return x - t; }
double ldexp(double x, int e)
{
    while (e > 1000)  { x *= 0x1p1000;  e -= 1000; }
    while (e < -1000) { x *= 0x1p-1000; e += 1000; }
    {   union { double d; unsigned long long u; } s;
        s.u = (unsigned long long)(1023 + e) << 52;
        return x * s.d; }
}
double frexp(double x, int *e)
{
    union { double d; unsigned long long u; } v;
    int ex;
    v.d = x;
    ex = (int)((v.u >> 52) & 0x7FF);
    if (ex == 0) {                                 /* zero or subnormal     */
        if (x == 0) { *e = 0; return x; }
        v.d = x * 0x1p64; ex = (int)((v.u >> 52) & 0x7FF) - 64;
    }
    if (ex == 0x7FF) { *e = 0; return x; }         /* inf / nan             */
    *e = ex - 1022;
    v.u = (v.u & ~(0x7FFull << 52)) | (1022ull << 52);
    return v.d;
}

/* ---- rand_s: the TLS entropy source, one 32-bit word ----------------------
 * 0 on success, as Microsoft's rand_s; 22 (EINVAL) when no source qualifies
 * (tls_entropy.h refuses rather than handing out weak bytes). */
int tls_entropy_get(unsigned char *out, int n);
int rand_s(unsigned int *v)
{
    unsigned char b[4];
    if (!v || !tls_entropy_get(b, 4)) return 22;
    *v = (unsigned)b[0] | (unsigned)b[1] << 8 | (unsigned)b[2] << 16 | (unsigned)b[3] << 24;
    return 0;
}

