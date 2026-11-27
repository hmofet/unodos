/* ===========================================================================
 * exfat.c - native exFAT, read and write (exfat.h).
 *
 * Written from Microsoft's published exFAT specification (2019). The shape
 * follows fat.c's handle layer on purpose - nodes shared by every handle on a
 * file, a cluster map for seeks, orphaned nodes that keep a replaced file's
 * bytes until their last close, a yield between clusters for a task - so the
 * two drivers behave alike above pc64_fs.c.
 *
 * WHAT EXFAT IS, BRIEFLY. A boot sector; one FAT of 32-bit entries, used only
 * by files whose clusters are not contiguous; an ALLOCATION BITMAP (one bit per
 * cluster) that is the real record of what is free; an UP-CASE table, because
 * names compare case-insensitively and every name carries a hash of its
 * up-cased form; and directories of 32-byte entries grouped into ENTRY SETS: a
 * File entry (attributes, times, a checksum over the set), a Stream Extension
 * (first cluster, length, valid length, the name's length and hash, and the
 * NoFatChain flag that says "contiguous, do not read the FAT"), and File Name
 * entries of 15 UTF-16 characters each.
 *
 * Sectors are addressed in the block layer's 512-byte units whatever the
 * volume's own sector size (512 to 4096).
 * ======================================================================== */
#include "exfat.h"
#include "blkdev.h"
#include "partwalk.h"
#include "uno_debug.h"
#include "string.h"
#include <stdint.h>
#include <stdlib.h>
#ifdef UNO_UUI
#include "../unosched/uno_task.h"
#endif

/* the build marker tools/mkrelease.sh looks for in a release image */
const char uno_exfat_marker[] = "UNODOS-EXFAT-DRIVER";

#define XMAXVOL 8
#define SECT    512
#define XCH_N   16
#define XBULK   64                                  /* sectors per bulk transfer */
#define XMAPSTEP 64u
#define EOC     0xFFFFFFFFu

unsigned long long uno_time_wall_us(void);          /* pc64_tasks.c (a stub on the host) */

typedef struct {
    uno_bdev *dev;
    uint64_t  part;                                 /* partition start, 512-units  */
    int       s512;                                 /* 512-units per volume sector */
    uint64_t  fat;                                  /* FAT start, 512-units        */
    uint64_t  heap;                                 /* cluster 2, 512-units        */
    uint32_t  nclus;
    uint32_t  root;
    uint32_t  cshift;                               /* log2 bytes per cluster      */
    uint32_t  serial;
    char      label[48];
    uint32_t *bmc; uint32_t nbmc;                   /* the bitmap's clusters       */
    uint64_t  bmlen;
    uint16_t *up;                                   /* the up-case table, 64K      */
    long long freec;                                /* -1 = not counted            */
    uint32_t  hint;
    uint64_t  rootlen;                              /* root directory bytes        */
} xvol;

static xvol g_x[XMAXVOL];
static int  g_nx, g_xdone;
static unsigned long g_xgen = 1;

/* ---- the sector cache, as fat.c's --------------------------------------------- */
typedef struct {
    uno_bdev *dev; uint64_t lba; int valid, dirty, age;
    uint8_t buf[SECT] __attribute__((aligned(128)));
} xline;
static xline g_xc[XCH_N];
static int   g_xclock;
static uint8_t g_xbulk[XBULK * SECT] __attribute__((aligned(128)));

static void xc_flush(xline *c) { if (c->valid && c->dirty) { c->dev->write(c->dev, c->lba, 1, c->buf); c->dirty = 0; } }
static xline *xc_get(uno_bdev *dev, uint64_t lba)
{
    int i, victim = 0, oldest = 0x7fffffff;
    for (i = 0; i < XCH_N; i++)
        if (g_xc[i].valid && g_xc[i].dev == dev && g_xc[i].lba == lba) { g_xc[i].age = ++g_xclock; return &g_xc[i]; }
    for (i = 0; i < XCH_N; i++) {
        if (!g_xc[i].valid) { victim = i; break; }
        if (g_xc[i].age < oldest) { oldest = g_xc[i].age; victim = i; }
    }
    xc_flush(&g_xc[victim]);
    g_xc[victim].dev = dev; g_xc[victim].lba = lba; g_xc[victim].valid = 1;
    g_xc[victim].dirty = 0; g_xc[victim].age = ++g_xclock;
    if (!dev->read(dev, lba, 1, g_xc[victim].buf)) { g_xc[victim].valid = 0; return 0; }
    return &g_xc[victim];
}
static void xc_sync(void) { int i; for (i = 0; i < XCH_N; i++) xc_flush(&g_xc[i]); }
static void xc_range(uno_bdev *dev, uint64_t lba, uint32_t n, int drop)
{
    int i;
    for (i = 0; i < XCH_N; i++)
        if (g_xc[i].valid && g_xc[i].dev == dev && g_xc[i].lba >= lba && g_xc[i].lba < lba + n) {
            if (drop) { g_xc[i].valid = 0; g_xc[i].dirty = 0; } else xc_flush(&g_xc[i]);
        }
}

static uint16_t r16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t r32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t r64(const uint8_t *p) { return (uint64_t)r32(p) | (uint64_t)r32(p + 4) << 32; }
static void w16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void w32(uint8_t *p, uint32_t v) { w16(p, (uint16_t)v); w16(p + 2, (uint16_t)(v >> 16)); }
static void w64(uint8_t *p, uint64_t v) { w32(p, (uint32_t)v); w32(p + 4, (uint32_t)(v >> 32)); }

static uint64_t csize(const xvol *v) { return 1ull << v->cshift; }
static uint64_t clba(const xvol *v, uint32_t c) { return v->heap + ((uint64_t)(c - 2) << (v->cshift - 9)); }
static uint32_t c512(const xvol *v) { return 1u << (v->cshift - 9); }

/* ---- the FAT and the bitmap ----------------------------------------------------- */
static uint32_t fat_get(xvol *v, uint32_t c)
{
    xline *l = xc_get(v->dev, v->fat + (uint64_t)c * 4 / SECT);
    return l ? r32(l->buf + (c * 4) % SECT) : EOC;
}
static void fat_set(xvol *v, uint32_t c, uint32_t val)
{
    xline *l = xc_get(v->dev, v->fat + (uint64_t)c * 4 / SECT);
    if (l) { w32(l->buf + (c * 4) % SECT, val); l->dirty = 1; }
}
static int bm_loc(xvol *v, uint32_t c, uint64_t *lba, int *byte, int *bit)
{
    uint64_t b = (uint64_t)(c - 2) / 8, ci = b >> v->cshift;
    if (c < 2 || c >= v->nclus + 2 || ci >= v->nbmc) return 0;
    *lba = clba(v, v->bmc[ci]) + (b & (csize(v) - 1)) / SECT;
    *byte = (int)((b & (csize(v) - 1)) % SECT);
    *bit = (int)((c - 2) & 7);
    return 1;
}
static int bm_get(xvol *v, uint32_t c)
{
    uint64_t lba; int by, bi; xline *l;
    if (!bm_loc(v, c, &lba, &by, &bi)) return 1;
    l = xc_get(v->dev, lba);
    return l ? (l->buf[by] >> bi) & 1 : 1;
}
static void bm_set(xvol *v, uint32_t c, int on)
{
    uint64_t lba; int by, bi; xline *l;
    if (!bm_loc(v, c, &lba, &by, &bi)) return;
    l = xc_get(v->dev, lba);
    if (!l) return;
    if (on) l->buf[by] |= (uint8_t)(1 << bi); else l->buf[by] &= (uint8_t)~(1 << bi);
    l->dirty = 1;
    if (v->freec >= 0) v->freec += on ? -1 : 1;
}
static uint32_t bm_alloc(xvol *v, uint32_t want)  /* want = preferred cluster, or 0 */
{
    uint32_t c, end = v->nclus + 2, start;
    if (want >= 2 && want < end && !bm_get(v, want)) { bm_set(v, want, 1); return want; }
    start = v->hint >= 2 && v->hint < end ? v->hint : 2;
    for (c = start; c < end; c++) if (!bm_get(v, c)) { bm_set(v, c, 1); v->hint = c + 1; return c; }
    for (c = 2; c < start; c++) if (!bm_get(v, c)) { bm_set(v, c, 1); v->hint = c + 1; return c; }
    return 0;
}

/* ---- chains: a contiguous run (NoFatChain) or a FAT chain ---------------------------- */
typedef struct {
    uint32_t first;
    int      nofat;
    uint32_t *map; uint32_t nmap, capmap;           /* every XMAPSTEP-th cluster  */
    uint32_t cur_idx, cur_clus;
} xchain;

static void ch_reset(xchain *ch) { ch->nmap = 0; ch->cur_idx = 0; ch->cur_clus = 0; }
static uint32_t ch_at(xvol *v, xchain *ch, uint32_t idx)
{
    uint32_t i, c, j;
    if (ch->first < 2) return 0;
    if (ch->nofat) return ch->first + idx < v->nclus + 2 ? ch->first + idx : 0;
    if (!ch->nmap) {
        if (!ch->capmap) { ch->map = (uint32_t *)malloc(16 * sizeof(uint32_t)); ch->capmap = ch->map ? 16 : 0; }
        if (ch->capmap) { ch->map[0] = ch->first; ch->nmap = 1; }
    }
    j = idx / XMAPSTEP;
    if (ch->nmap && j >= ch->nmap) j = ch->nmap - 1;
    if (ch->nmap) { i = j * XMAPSTEP; c = ch->map[j]; } else { i = 0; c = ch->first; }
    if (ch->cur_clus && ch->cur_idx <= idx && ch->cur_idx > i) { i = ch->cur_idx; c = ch->cur_clus; }
    while (i < idx) {
        uint32_t nx = fat_get(v, c);
        if (nx < 2 || nx >= v->nclus + 2) return 0;
        c = nx; i++;
        if (i % XMAPSTEP == 0 && i / XMAPSTEP == ch->nmap) {
            if (ch->nmap == ch->capmap) {
                uint32_t nc = ch->capmap ? ch->capmap * 2 : 16;
                uint32_t *m = (uint32_t *)realloc(ch->map, nc * sizeof(uint32_t));
                if (m) { ch->map = m; ch->capmap = nc; }
            }
            if (ch->nmap < ch->capmap) ch->map[ch->nmap++] = c;
        }
    }
    ch->cur_idx = idx; ch->cur_clus = c;
    return c;
}

/* free `count` clusters of a chain starting at index `from` (for truncation) */
static void ch_free_from(xvol *v, xchain *ch, uint32_t from, uint32_t count)
{
    uint32_t k;
    if (ch->nofat) { for (k = from; k < count; k++) bm_set(v, ch->first + k, 0); return; }
    {
        uint32_t c = from ? ch_at(v, ch, from) : ch->first, guard = 0;
        while (c >= 2 && c < v->nclus + 2 && guard++ < count) {
            uint32_t nx = fat_get(v, c);
            bm_set(v, c, 0);
            fat_set(v, c, 0);
            if (nx == EOC) break;
            c = nx;
        }
    }
}

/* Make a chain `want` clusters long; it was `have`. Keeps NoFatChain while the
 * next cluster is free, and converts to a FAT chain when it is not. 1 = ok. */
static int ch_grow(xvol *v, xchain *ch, uint32_t have, uint32_t want)
{
    uint32_t last = have ? ch_at(v, ch, have - 1) : 0, k;
    if (have && !last) return 0;
    for (k = have; k < want; k++) {
        uint32_t c = bm_alloc(v, last ? last + 1 : 0);
        if (!c) return 0;
        if (!last) { ch->first = c; ch->nofat = 1; ch_reset(ch); }
        else if (c != last + 1 && ch->nofat) {
            /* no longer contiguous: write the FAT for what is there first */
            uint32_t i;
            for (i = 0; i + 1 < k; i++) fat_set(v, ch->first + i, ch->first + i + 1);
            fat_set(v, ch->first + k - 1, c);
            ch->nofat = 0; ch_reset(ch);
        } else if (!ch->nofat) fat_set(v, last, c);
        if (!ch->nofat) fat_set(v, c, EOC);
        last = c;
        if ((k & 255) == 0) uno_dbg_heartbeat();
    }
    return 1;
}

/* ---- names --------------------------------------------------------------------- */
static int u8to16(const char *s, uint16_t *out, int cap)
{
    int n = 0;
    while (*s) {
        uint32_t c = (uint8_t)*s++;
        int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        if (c >= 0x80 && c < 0xC0) return -1;
        if (more) c &= (0x3Fu >> more);
        while (more--) { if (((uint8_t)*s & 0xC0) != 0x80) return -1; c = (c << 6) | ((uint8_t)*s++ & 0x3F); }
        if (c >= 0x10000) { if (n + 2 > cap) return -1; c -= 0x10000; out[n++] = (uint16_t)(0xD800 + (c >> 10)); out[n++] = (uint16_t)(0xDC00 + (c & 0x3FF)); }
        else { if (n + 1 > cap) return -1; out[n++] = (uint16_t)c; }
    }
    return n;
}
static void u16to8(const uint16_t *u, int n, char *out, int cap)
{
    int i, o = 0;
    for (i = 0; i < n; i++) {
        uint32_t c = u[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n) { c = 0x10000 + ((c - 0xD800) << 10) + (u[i + 1] - 0xDC00); i++; }
        if (c < 0x80) { if (o + 1 >= cap) break; out[o++] = (char)c; }
        else if (c < 0x800) { if (o + 2 >= cap) break; out[o++] = (char)(0xC0 | (c >> 6)); out[o++] = (char)(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) { if (o + 3 >= cap) break; out[o++] = (char)(0xE0 | (c >> 12)); out[o++] = (char)(0x80 | ((c >> 6) & 0x3F)); out[o++] = (char)(0x80 | (c & 0x3F)); }
        else { if (o + 4 >= cap) break; out[o++] = (char)(0xF0 | (c >> 18)); out[o++] = (char)(0x80 | ((c >> 12) & 0x3F)); out[o++] = (char)(0x80 | ((c >> 6) & 0x3F)); out[o++] = (char)(0x80 | (c & 0x3F)); }
    }
    out[o] = 0;
}
static uint16_t upc(const xvol *v, uint16_t c) { return v->up ? v->up[c] : (c >= 'a' && c <= 'z') ? (uint16_t)(c - 32) : c; }
static int name_eq(const xvol *v, const uint16_t *a, int na, const uint16_t *b, int nb)
{
    int i;
    if (na != nb) return 0;
    for (i = 0; i < na; i++) if (upc(v, a[i]) != upc(v, b[i])) return 0;
    return 1;
}
static uint16_t name_hash(const xvol *v, const uint16_t *n, int len)
{
    uint16_t h = 0; int i;
    for (i = 0; i < len; i++) {
        uint16_t c = upc(v, n[i]);
        h = (uint16_t)(((h & 1) ? 0x8000 : 0) + (h >> 1) + (c & 0xFF));
        h = (uint16_t)(((h & 1) ? 0x8000 : 0) + (h >> 1) + (c >> 8));
    }
    return h;
}

/* ---- directories ------------------------------------------------------------------ */
typedef struct {                                    /* where an entry set lives */
    int      n;
    uint64_t lba[19];
    uint16_t off[19];
} xloc;

typedef struct {
    xchain   ch;
    uint64_t len;                                   /* bytes                    */
    int      root;
    xloc     self;                                  /* its own set (not root)   */
} xdir;

typedef struct {
    uint8_t  attr;
    uint32_t first;
    int      nofat;
    uint64_t len, vdl;
    uint16_t name[256]; int nlen;
    xloc     loc;
    uint64_t idx;                                   /* entry index of the set   */
} xinfo;

static int dir_slot(xvol *v, xdir *d, uint64_t idx, uint64_t *lba, uint16_t *off)
{
    uint64_t b = idx * 32;
    uint32_t c;
    if (b >= d->len) return 0;
    c = ch_at(v, &d->ch, (uint32_t)(b >> v->cshift));
    if (!c) return 0;
    *lba = clba(v, c) + (b & (csize(v) - 1)) / SECT;
    *off = (uint16_t)(b % SECT);
    return 1;
}
static uint8_t *slot_ptr(xvol *v, uint64_t lba, uint16_t off, xline **lo)
{
    xline *l = xc_get(v->dev, lba);
    if (lo) *lo = l;
    return l ? l->buf + off : 0;
}

/* read the set starting at entry `idx` (a File entry); 1 = valid */
static int set_read(xvol *v, xdir *d, uint64_t idx, xinfo *x)
{
    uint8_t e[32];
    uint64_t lba; uint16_t off;
    int sc, k, nn = 0;
    uint8_t *p;
    if (!dir_slot(v, d, idx, &lba, &off) || !(p = slot_ptr(v, lba, off, 0))) return 0;
    if (p[0] != 0x85) return 0;
    sc = p[1];
    if (sc < 2 || sc > 18) return 0;
    x->attr = (uint8_t)r16(p + 4);
    x->loc.n = 0; x->idx = idx;
    x->loc.lba[x->loc.n] = lba; x->loc.off[x->loc.n++] = off;
    for (k = 1; k <= sc; k++) {
        if (!dir_slot(v, d, idx + (uint64_t)k, &lba, &off) || !(p = slot_ptr(v, lba, off, 0))) return 0;
        memcpy(e, p, 32);
        x->loc.lba[x->loc.n] = lba; x->loc.off[x->loc.n++] = off;
        if (k == 1) {
            if (e[0] != 0xC0) return 0;
            x->nofat = (e[1] & 2) != 0;
            x->nlen = e[3];
            x->vdl = r64(e + 8);
            x->first = r32(e + 20);
            x->len = r64(e + 24);
        } else {
            int j;
            if (e[0] != 0xC1) return 0;
            for (j = 0; j < 15 && nn < x->nlen && nn < 255; j++) x->name[nn++] = r16(e + 2 + 2 * j);
        }
    }
    x->nlen = nn;
    return 1;
}

static uint16_t set_checksum(xvol *v, const xloc *L)
{
    uint16_t s = 0; int i, j;
    for (i = 0; i < L->n; i++) {
        uint8_t *p = slot_ptr(v, L->lba[i], L->off[i], 0);
        if (!p) return 0;
        for (j = 0; j < 32; j++) {
            if (i == 0 && (j == 2 || j == 3)) continue;
            s = (uint16_t)(((s & 1) ? 0x8000 : 0) + (s >> 1) + p[j]);
        }
    }
    return s;
}
static void set_rechecksum(xvol *v, const xloc *L)
{
    uint16_t s = set_checksum(v, L);
    xline *l; uint8_t *p = slot_ptr(v, L->lba[0], L->off[0], &l);
    if (p) { w16(p + 2, s); l->dirty = 1; }
}

static int dir_find(xvol *v, xdir *d, const uint16_t *nm, int nn, xinfo *x)
{
    uint64_t i, total = d->len / 32;
    for (i = 0; i < total; i++) {
        uint64_t lba; uint16_t off; uint8_t *p;
        if (!dir_slot(v, d, i, &lba, &off) || !(p = slot_ptr(v, lba, off, 0))) return 0;
        if (p[0] == 0x00) return 0;
        if (p[0] != 0x85) continue;
        if (set_read(v, d, i, x)) {
            if (name_eq(v, nm, nn, x->name, x->nlen)) return 1;
            i += (uint64_t)x->loc.n - 1;
        }
    }
    return 0;
}

static void dir_root(xvol *v, xdir *d)
{
    memset(d, 0, sizeof *d);
    d->ch.first = v->root; d->ch.nofat = 0;
    d->len = v->rootlen; d->root = 1;
}
static void dir_of(xvol *v, const xinfo *x, xdir *d)
{
    (void)v;
    memset(d, 0, sizeof *d);
    d->ch.first = x->first; d->ch.nofat = x->nofat;
    d->len = x->len; d->self = x->loc;
}
static void dir_free(xdir *d) { free(d->ch.map); d->ch.map = 0; d->ch.capmap = 0; }

/* walk to the parent folder of `path`; the leaf goes to leaf[] (UTF-16) */
static int resolve(xvol *v, const char *path, xdir *parent, uint16_t *leaf, int *nleaf)
{
    const char *seg = path;
    dir_root(v, parent);
    while (*seg == '\\' || *seg == '/') seg++;
    if (!*seg) return 0;
    for (;;) {
        const char *sl = seg;
        char part[256]; int pl = 0, n;
        uint16_t u[256];
        while (*sl && *sl != '\\' && *sl != '/') sl++;
        while (seg < sl) { if (pl >= 255) return 0; part[pl++] = *seg++; }
        part[pl] = 0;
        if (!pl || (part[0] == '.' && (!part[1] || (part[1] == '.' && !part[2])))) return 0;
        n = u8to16(part, u, 255);
        if (n <= 0) return 0;
        if (!*sl || !sl[1]) { memcpy(leaf, u, (size_t)n * 2); *nleaf = n; return 1; }
        {
            xinfo x;
            if (!dir_find(v, parent, u, n, &x) || !(x.attr & 0x10)) { dir_free(parent); return 0; }
            dir_free(parent);
            dir_of(v, &x, parent);
        }
        seg = sl + 1;
    }
}

/* the parent's view of a directory's length changed (it grew) */
static void dir_update_len(xvol *v, xdir *d)
{
    xline *l; uint8_t *p;
    if (d->root || d->self.n < 2) { if (d->root) v->rootlen = d->len; return; }
    p = slot_ptr(v, d->self.lba[1], d->self.off[1], &l);
    if (!p) return;
    p[1] = (uint8_t)((p[1] & ~2) | 1 | (d->ch.nofat ? 2 : 0));
    w32(p + 20, d->ch.first);
    w64(p + 8, d->len); w64(p + 24, d->len);
    l->dirty = 1;
    set_rechecksum(v, &d->self);
}

static uint32_t stamp_now(void)
{
    unsigned long long us = uno_time_wall_us();
    long long s = (long long)(us / 1000000ull), days = s / 86400, rem = s % 86400;
    long long y, m, d, era, doe, yoe, doy, mp;
    if (!us) return (uint32_t)(((2026 - 1980) << 25) | (1 << 21) | (1 << 16));
    days += 719468; era = days / 146097; doe = days - era * 146097;
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = yoe + era * 400; doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153; d = doy - (153 * mp + 2) / 5 + 1; m = mp < 10 ? mp + 3 : mp - 9; y += m <= 2;
    if (y < 1980) y = 1980;
    return (uint32_t)(((y - 1980) << 25) | (m << 21) | (d << 16) | ((rem / 3600) << 11) | (((rem / 60) % 60) << 5) | ((rem % 60) / 2));
}

/* a run of n free entries, growing the folder if it has none */
static int dir_alloc(xvol *v, xdir *d, int n, uint64_t *idx_out)
{
    uint64_t i, total = d->len / 32, run = 0, start = 0;
    for (i = 0; i < total; i++) {
        uint64_t lba; uint16_t off; uint8_t *p;
        if (!dir_slot(v, d, i, &lba, &off) || !(p = slot_ptr(v, lba, off, 0))) return 0;
        if (p[0] < 0x80) {                            /* unused or deleted */
            if (!run) start = i;
            if (++run == (uint64_t)n) { *idx_out = start; return 1; }
        } else run = 0;
    }
    /* grow by a cluster of empty entries */
    {
        uint32_t have = (uint32_t)(d->len >> v->cshift), c, s;
        if (!ch_grow(v, &d->ch, have, have + 1)) return 0;
        c = ch_at(v, &d->ch, have);
        for (s = 0; s < c512(v); s++) {
            xline *l = xc_get(v->dev, clba(v, c) + s);
            if (!l) return 0;
            memset(l->buf, 0, SECT); l->dirty = 1;
        }
        d->len += csize(v);
        dir_update_len(v, d);
        if (!run) start = total;
        *idx_out = start;
        return 1;
    }
}

/* write a new entry set for name (attr 0x10 folder / 0x20 file) */
static int set_create(xvol *v, xdir *d, const uint16_t *nm, int nn, uint8_t attr,
                      uint32_t first, int nofat, uint64_t len, xinfo *x)
{
    int nnames = (nn + 14) / 15, total = 2 + nnames, k;
    uint64_t idx;
    uint32_t now = stamp_now();
    if (nn < 1 || nn > 255) return 0;
    if (!dir_alloc(v, d, total, &idx)) return 0;
    x->loc.n = 0;
    for (k = 0; k < total; k++) {
        uint64_t lba; uint16_t off; xline *l; uint8_t *p;
        if (!dir_slot(v, d, idx + (uint64_t)k, &lba, &off) || !(p = slot_ptr(v, lba, off, &l))) return 0;
        memset(p, 0, 32);
        if (k == 0) {
            p[0] = 0x85; p[1] = (uint8_t)(total - 1); w16(p + 4, attr);
            w32(p + 8, now); w32(p + 12, now); w32(p + 16, now);
        } else if (k == 1) {
            p[0] = 0xC0; p[1] = (uint8_t)(1 | (nofat ? 2 : 0)); p[3] = (uint8_t)nn;
            w16(p + 4, name_hash(v, nm, nn));
            w64(p + 8, len); w32(p + 20, first); w64(p + 24, len);
        } else {
            int j, base = (k - 2) * 15;
            p[0] = 0xC1;
            for (j = 0; j < 15; j++) w16(p + 2 + 2 * j, base + j < nn ? nm[base + j] : 0);
        }
        l->dirty = 1;
        x->loc.lba[x->loc.n] = lba; x->loc.off[x->loc.n++] = off;
    }
    set_rechecksum(v, &x->loc);
    x->attr = attr; x->first = first; x->nofat = nofat; x->len = x->vdl = len;
    memcpy(x->name, nm, (size_t)nn * 2); x->nlen = nn; x->idx = idx;
    return 1;
}
static void set_delete(xvol *v, const xloc *L)
{
    int i;
    for (i = 0; i < L->n; i++) {
        xline *l; uint8_t *p = slot_ptr(v, L->lba[i], L->off[i], &l);
        if (p) { p[0] &= 0x7F; l->dirty = 1; }
    }
}

/* ---- mount --------------------------------------------------------------------- */
static int load_upcase(xvol *v, uint32_t first, uint64_t len)
{
    uint64_t i, n = len / 2, u = 0;
    xchain ch; memset(&ch, 0, sizeof ch);
    ch.first = first; ch.nofat = 0;
    v->up = (uint16_t *)malloc(65536 * 2);
    if (!v->up) return 0;
    for (i = 0; i < 65536; i++) v->up[i] = (uint16_t)i;
    for (i = 0; i < n && u < 65536; i++) {
        uint64_t b = i * 2;
        uint32_t c = ch_at(v, &ch, (uint32_t)(b >> v->cshift));
        xline *l;
        uint16_t val;
        if (!c) { c = first + (uint32_t)(b >> v->cshift); }     /* contiguous fallback */
        l = xc_get(v->dev, clba(v, c) + (b & (csize(v) - 1)) / SECT);
        if (!l) break;
        val = r16(l->buf + b % SECT);
        if (val == 0xFFFF && i + 1 < n) {              /* a run of identity mappings */
            uint64_t b2 = (i + 1) * 2;
            uint32_t c2 = ch_at(v, &ch, (uint32_t)(b2 >> v->cshift));
            xline *l2;
            if (!c2) c2 = first + (uint32_t)(b2 >> v->cshift);
            l2 = xc_get(v->dev, clba(v, c2) + (b2 & (csize(v) - 1)) / SECT);
            if (!l2) break;
            u += r16(l2->buf + b2 % SECT);
            i++;
            continue;
        }
        v->up[u++] = val;
    }
    free(ch.map);
    return 1;
}

static int x_mount(uno_bdev *dev, unsigned long long first, unsigned long long sectors, void *ctx)
{
    uint8_t bs[SECT];
    xvol v;
    int bps, spc;
    (void)ctx; (void)sectors;
    if (g_nx >= XMAXVOL || !dev->read(dev, first, 1, bs)) return 0;
    if (memcmp(bs + 3, "EXFAT   ", 8) || bs[510] != 0x55 || bs[511] != 0xAA) return 0;
    bps = bs[108]; spc = bs[109];
    if (bps < 9 || bps > 12 || bps + spc > 25 || bs[110] < 1) return 0;
    memset(&v, 0, sizeof v);
    v.dev = dev; v.part = first; v.s512 = 1 << (bps - 9);
    v.fat = first + (uint64_t)r32(bs + 80) * (uint64_t)v.s512;
    v.heap = first + (uint64_t)r32(bs + 88) * (uint64_t)v.s512;
    v.nclus = r32(bs + 92);
    v.root = r32(bs + 96);
    v.serial = r32(bs + 100);
    v.cshift = (uint32_t)(bps + spc);
    v.freec = -1; v.hint = 2;
    if (v.nclus < 1 || v.root < 2 || v.heap >= dev->sectors) return 0;
    g_x[g_nx] = v;                                   /* fat_get needs it in place */
    {
        xvol *pv = &g_x[g_nx];
        xchain rc; uint32_t c = pv->root, n = 0;
        xdir root;
        uint64_t i;
        while (c >= 2 && c < pv->nclus + 2 && n < 0x100000) { n++; c = fat_get(pv, c); if (c == EOC) break; }
        pv->rootlen = (uint64_t)n << pv->cshift;
        (void)rc;
        dir_root(pv, &root);
        for (i = 0; i < root.len / 32; i++) {
            uint64_t lba; uint16_t off; uint8_t *p;
            if (!dir_slot(pv, &root, i, &lba, &off) || !(p = slot_ptr(pv, lba, off, 0))) break;
            if (p[0] == 0x00) break;
            if (p[0] == 0x81 && !pv->bmc) {
                uint32_t bf = r32(p + 20); uint64_t bl = r64(p + 24);
                uint32_t k, nc = (uint32_t)((bl + csize(pv) - 1) >> pv->cshift);
                xchain bc; memset(&bc, 0, sizeof bc); bc.first = bf;
                pv->bmc = (uint32_t *)malloc((nc ? nc : 1) * sizeof(uint32_t));
                if (!pv->bmc) break;
                for (k = 0; k < nc; k++) { uint32_t cc = ch_at(pv, &bc, k); pv->bmc[k] = cc ? cc : bf + k; }
                free(bc.map);
                pv->nbmc = nc; pv->bmlen = bl;
            } else if (p[0] == 0x82 && !pv->up) {
                load_upcase(pv, r32(p + 20), r64(p + 24));
            } else if (p[0] == 0x83) {
                uint16_t lab[11]; int k, nlab = p[1] > 11 ? 11 : p[1];
                for (k = 0; k < nlab; k++) lab[k] = r16(p + 2 + 2 * k);
                u16to8(lab, nlab, pv->label, sizeof pv->label);
            }
        }
        dir_free(&root);
        if (!pv->bmc) return 0;                    /* no bitmap: not a usable exFAT */
    }
    g_nx++;
    return 1;
}

void uno_exfat_init(void)
{
    int i, n;
    if (g_xdone) return;
    g_xdone = 1;
    uno_blk_init();
    n = uno_blk_count();
    for (i = 0; i < n; i++) { uno_bdev *d = uno_blk_get(i); if (d) uno_part_walk(d, x_mount, 0); }
}

void uno_exfat_remount(void)
{
    int i;
    for (i = 0; i < XCH_N; i++) { g_xc[i].valid = 0; g_xc[i].dirty = 0; }
    for (i = 0; i < g_nx; i++) { free(g_x[i].bmc); free(g_x[i].up); }
    memset(g_x, 0, sizeof g_x);
    g_nx = 0; g_xdone = 0; g_xgen++;
    uno_exfat_init();
}

int uno_exfat_volumes(void) { return g_nx; }
const char *uno_exfat_label(int vol) { return vol >= 0 && vol < g_nx ? g_x[vol].label : ""; }
unsigned int uno_exfat_serial(int vol) { return vol >= 0 && vol < g_nx ? g_x[vol].serial : 0; }
int uno_exfat_writable(int vol) { return vol >= 0 && vol < g_nx && g_x[vol].dev->write != 0; }

long long uno_exfat_free_bytes(int vol)
{
    xvol *v;
    if (vol < 0 || vol >= g_nx) return -1;
    v = &g_x[vol];
    if (v->freec < 0) {
        uint32_t c; long long n = 0;
        for (c = 2; c < v->nclus + 2; c++) { if (!bm_get(v, c)) n++; if ((c & 0xFFFF) == 0) uno_dbg_heartbeat(); }
        v->freec = n;
    }
    return v->freec << v->cshift;
}

/* ===========================================================================
 * Files by handle
 * ======================================================================== */
struct xnode {
    int       vol;
    unsigned long mgen;
    int       live;                                 /* has an entry set       */
    xloc      loc;
    xchain    ch;
    uint64_t  size;
    int       dirty, refs, temp;
    unsigned long gen;
    struct xnode *next;
};
static struct xnode *g_xn;
struct uno_exfat_file { struct xnode *n; int mode; };

static int xn_alive(struct xnode *n) { return n->mgen == g_xgen; }
static uint32_t xn_clusters(struct xnode *n, uint64_t sz)
{ xvol *v = &g_x[n->vol]; return (uint32_t)((sz + csize(v) - 1) >> v->cshift); }

static struct xnode *xn_find(int vol, const xloc *L)
{
    struct xnode *n;
    for (n = g_xn; n; n = n->next)
        if (n->vol == vol && n->live && xn_alive(n) && n->loc.lba[0] == L->lba[0] && n->loc.off[0] == L->off[0]) return n;
    return 0;
}
static int chain_in_use(int vol, uint32_t first)
{
    struct xnode *n;
    for (n = g_xn; n; n = n->next) if (n->vol == vol && xn_alive(n) && n->ch.first == first) return 1;
    return 0;
}
static void chain_release(xvol *v, int vol, uint32_t first, int nofat, uint64_t len)
{
    xchain ch;
    if (first < 2 || chain_in_use(vol, first)) return;
    memset(&ch, 0, sizeof ch); ch.first = first; ch.nofat = nofat;
    ch_free_from(v, &ch, 0, (uint32_t)((len + csize(v) - 1) >> v->cshift) + (nofat ? 0 : 0x7FFFFFFF));
    free(ch.map);
}

static int xn_sync(struct xnode *n)
{
    xvol *v = &g_x[n->vol];
    if (!xn_alive(n)) return 0;
    if (n->dirty && n->live && n->loc.n >= 2) {
        xline *l; uint8_t *p = slot_ptr(v, n->loc.lba[1], n->loc.off[1], &l);
        if (!p) return 0;
        p[1] = (uint8_t)(1 | (n->ch.nofat ? 2 : 0));
        w64(p + 8, n->size); w32(p + 20, n->ch.first); w64(p + 24, n->size);
        l->dirty = 1;
        p = slot_ptr(v, n->loc.lba[0], n->loc.off[0], &l);
        if (p) { w32(p + 12, stamp_now()); p[4] |= 0x20; l->dirty = 1; }
        set_rechecksum(v, &n->loc);
        n->dirty = 0;
    }
    xc_sync();
    return 1;
}

uno_exfat_file *uno_exfat_open(int vol, const char *path, int mode)
{
    xvol *v; xdir d; uint16_t leaf[256]; int nl;
    xinfo x; struct xnode *n; uno_exfat_file *h;
    int rw = (mode & UNO_FO_RDWR) != 0;
    if (vol < 0 || vol >= g_nx) return 0;
    v = &g_x[vol];
    if (rw && !v->dev->write) return 0;
    if (!resolve(v, path, &d, leaf, &nl)) return 0;
    if (!dir_find(v, &d, leaf, nl, &x)) {
        if (!(rw && (mode & UNO_FO_CREATE)) || !set_create(v, &d, leaf, nl, 0x20, 0, 0, 0, &x)) { dir_free(&d); return 0; }
        xc_sync();
    }
    dir_free(&d);
    if (x.attr & 0x10) return 0;
    h = (uno_exfat_file *)malloc(sizeof *h);
    if (!h) return 0;
    n = xn_find(vol, &x.loc);
    if (!n) {
        n = (struct xnode *)calloc(1, sizeof *n);
        if (!n) { free(h); return 0; }
        n->vol = vol; n->mgen = g_xgen; n->live = 1; n->loc = x.loc;
        n->ch.first = x.first >= 2 ? x.first : 0; n->ch.nofat = x.nofat;
        n->size = n->ch.first ? x.len : 0;
        n->next = g_xn; g_xn = n;
    }
    n->refs++;
    if (mode & UNO_FO_TEMP) n->temp = 1;
    h->n = n; h->mode = mode;
    if (rw && (mode & UNO_FO_TRUNC) && n->size) uno_exfat_ftruncate(h, 0);
    return h;
}

void uno_exfat_close(uno_exfat_file *h)
{
    struct xnode *n, **pp;
    if (!h) return;
    n = h->n;
    if (h->mode & UNO_FO_RDWR) xn_sync(n);
    free(h);
    if (--n->refs > 0) return;
    for (pp = &g_xn; *pp; pp = &(*pp)->next) if (*pp == n) { *pp = n->next; break; }
    if (xn_alive(n)) {
        xvol *v = &g_x[n->vol];
        if (n->temp && n->live) { set_delete(v, &n->loc); n->live = 0; }
        if (!n->live && n->ch.first >= 2) {
            uint32_t f = n->ch.first;
            n->ch.first = 0;                          /* so chain_in_use skips us */
            {   xchain ch; memset(&ch, 0, sizeof ch); ch.first = f; ch.nofat = n->ch.nofat;
                if (!chain_in_use(n->vol, f)) ch_free_from(v, &ch, 0, xn_clusters(n, n->size));
                free(ch.map); }
        }
        xc_sync();
    }
    free(n->ch.map);
    free(n);
}

long long uno_exfat_fsize(uno_exfat_file *h) { return h && xn_alive(h->n) ? (long long)h->n->size : -1; }
int uno_exfat_fsync(uno_exfat_file *h) { return h ? xn_sync(h->n) : 0; }

static long long xn_io(struct xnode *n, uint64_t off, unsigned char *buf, uint64_t len, int write, int zero)
{
    xvol *v = &g_x[n->vol];
    uint64_t done = 0, cs = csize(v);
    while (done < len) {
        uint32_t idx = (uint32_t)((off + done) >> v->cshift), c;
        uint64_t in = (off + done) & (cs - 1);
        uint32_t s = (uint32_t)(in / SECT), b = (uint32_t)(in % SECT), spc = c512(v);
#ifdef UNO_UUI
        if (uno_task_self()) {
            unsigned long g = n->gen;
            uno_task_checkpoint();
            if (g != n->gen || !xn_alive(n)) return -1;
        }
#endif
        c = ch_at(v, &n->ch, idx);
        if (!c) return done ? (long long)done : -1;
        while (s < spc && done < len) {
            uint64_t want = len - done;
            if (b == 0 && want >= 2 * SECT) {
                uint32_t ns = spc - s;
                if ((uint64_t)ns * SECT > want) ns = (uint32_t)(want / SECT);
                if (ns > XBULK) ns = XBULK;
                if (ns >= 2) {
                    uint64_t lba = clba(v, c) + s;
                    size_t bytes = (size_t)ns * SECT;
                    if (write) {
                        if (zero) memset(g_xbulk, 0, bytes); else memcpy(g_xbulk, buf + done, bytes);
                        if (!v->dev->write(v->dev, lba, ns, g_xbulk)) return done ? (long long)done : -1;
                        xc_range(v->dev, lba, ns, 1);
                    } else {
                        xc_range(v->dev, lba, ns, 0);
                        if (!v->dev->read(v->dev, lba, ns, g_xbulk)) return done ? (long long)done : -1;
                        memcpy(buf + done, g_xbulk, bytes);
                    }
                    done += bytes; s += ns;
                    continue;
                }
            }
            {
                xline *l = xc_get(v->dev, clba(v, c) + s);
                uint64_t k = SECT - b;
                if (k > want) k = want;
                if (!l) return done ? (long long)done : -1;
                if (write) { if (zero) memset(l->buf + b, 0, (size_t)k); else memcpy(l->buf + b, buf + done, (size_t)k); l->dirty = 1; }
                else memcpy(buf + done, l->buf + b, (size_t)k);
                done += k; b = 0; s++;
            }
        }
    }
    return (long long)done;
}

long uno_exfat_pread(uno_exfat_file *h, unsigned long long off, void *buf, long len)
{
    struct xnode *n;
    if (!h || len < 0) return -1;
    n = h->n;
    if (!xn_alive(n)) return -1;
    if (off >= n->size || !len) return 0;
    if ((unsigned long long)len > n->size - off) len = (long)(n->size - off);
    return (long)xn_io(n, off, (unsigned char *)buf, (uint64_t)len, 0, 0);
}

static int xn_resize(struct xnode *n, uint64_t size)
{
    xvol *v = &g_x[n->vol];
    uint32_t have = n->ch.first ? xn_clusters(n, n->size) : 0, want = xn_clusters(n, size);
    if (n->ch.first && !have) have = 1;
    if (want > have) {
        if (!ch_grow(v, &n->ch, have, want)) return 0;
    } else if (want < have) {
        if (!want) {
            ch_free_from(v, &n->ch, 0, have);
            n->ch.first = 0; n->ch.nofat = 0; ch_reset(&n->ch);
        } else {
            if (!n->ch.nofat) {
                uint32_t keep = ch_at(v, &n->ch, want - 1), rest = keep ? fat_get(v, keep) : 0;
                if (!keep) return 0;
                fat_set(v, keep, EOC);
                if (rest >= 2 && rest != EOC) {
                    xchain t; memset(&t, 0, sizeof t); t.first = rest;
                    ch_free_from(v, &t, 0, have - want);
                    free(t.map);
                }
            } else ch_free_from(v, &n->ch, want, have);
            ch_reset(&n->ch);
        }
        n->gen++;
    }
    n->dirty = 1;
    return 1;
}

long uno_exfat_pwrite(uno_exfat_file *h, unsigned long long off, const void *buf, long len)
{
    struct xnode *n;
    if (!h || len < 0 || !(h->mode & UNO_FO_RDWR)) return -1;
    n = h->n;
    if (!xn_alive(n)) return -1;
    if (!len) return 0;
    if (off > n->size) {                            /* a hole reads as zeros */
        uint64_t old = n->size;
        if (!xn_resize(n, off)) return -1;
        n->size = off;
        if (xn_io(n, old, 0, off - old, 1, 1) != (long long)(off - old)) return -1;
    }
    if (off + (unsigned long long)len > n->size) {
        if (!xn_resize(n, off + (unsigned long long)len)) return -1;
        n->size = off + (unsigned long long)len;
    }
    n->dirty = 1;
    return (long)xn_io(n, off, (unsigned char *)buf, (uint64_t)len, 1, 0);
}

int uno_exfat_ftruncate(uno_exfat_file *h, unsigned long long size)
{
    struct xnode *n;
    if (!h || !(h->mode & UNO_FO_RDWR)) return 0;
    n = h->n;
    if (!xn_alive(n)) return 0;
    if (size > n->size) {
        uint64_t old = n->size;
        if (!xn_resize(n, size)) return 0;
        n->size = size;
        return xn_io(n, old, 0, size - old, 1, 1) == (long long)(size - old);
    }
    if (size == n->size) return 1;
    if (!xn_resize(n, size)) return 0;
    n->size = size;
    return 1;
}

/* ---- remove / replace / mkdir / listing ----------------------------------------------- */
int uno_exfat_remove(int vol, const char *path)
{
    xvol *v; xdir d; uint16_t leaf[256]; int nl; xinfo x; struct xnode *n;
    if (vol < 0 || vol >= g_nx) return 0;
    v = &g_x[vol];
    if (!v->dev->write || !resolve(v, path, &d, leaf, &nl)) return 0;
    if (!dir_find(v, &d, leaf, nl, &x) || (x.attr & 0x10)) { dir_free(&d); return 0; }
    dir_free(&d);
    n = xn_find(vol, &x.loc);
    set_delete(v, &x.loc);
    if (n) { n->live = 0; n->temp = 0; n->dirty = 0; }
    else chain_release(v, vol, x.first, x.nofat, x.len);
    xc_sync();
    return 1;
}

int uno_exfat_replace(int vol, const char *from, const char *to)
{
    xvol *v; xdir sd, td; uint16_t sl[256], tl[256]; int sn, tn;
    xinfo S, T; struct xnode *snode, *tnode;
    if (vol < 0 || vol >= g_nx) return 0;
    v = &g_x[vol];
    if (!v->dev->write || !resolve(v, from, &sd, sl, &sn)) return 0;
    if (!dir_find(v, &sd, sl, sn, &S) || (S.attr & 0x10)) { dir_free(&sd); return 0; }
    snode = xn_find(vol, &S.loc);
    if (snode) { xn_sync(snode); set_read(v, &sd, S.idx, &S); }
    if (!resolve(v, to, &td, tl, &tn)) { dir_free(&sd); return 0; }
    if (dir_find(v, &td, tl, tn, &T)) {
        if (T.attr & 0x10) { dir_free(&sd); dir_free(&td); return 0; }
        if (T.loc.lba[0] == S.loc.lba[0] && T.loc.off[0] == S.loc.off[0]) { dir_free(&sd); dir_free(&td); return 1; }
        tnode = xn_find(vol, &T.loc);
        {   /* the target's set (and name) now describes the source's data */
            xline *l; uint8_t *p = slot_ptr(v, T.loc.lba[1], T.loc.off[1], &l);
            if (!p) { dir_free(&sd); dir_free(&td); return 0; }
            p[1] = (uint8_t)(1 | (S.nofat ? 2 : 0));
            w64(p + 8, S.len); w32(p + 20, S.first); w64(p + 24, S.len);
            l->dirty = 1;
            set_rechecksum(v, &T.loc);
        }
        set_delete(v, &S.loc);
        if (snode) { snode->loc = T.loc; snode->temp = 0; }
        if (tnode) { tnode->live = 0; tnode->temp = 0; tnode->dirty = 0; }
        else if (T.first != S.first) chain_release(v, vol, T.first, T.nofat, T.len);
    } else {
        xinfo N;
        if (!set_create(v, &td, tl, tn, S.attr, S.first, S.nofat, S.len, &N)) { dir_free(&sd); dir_free(&td); return 0; }
        /* the directories may be the same one: re-find the source before deleting it */
        if (dir_find(v, &sd, sl, sn, &S)) set_delete(v, &S.loc);
        if (snode) { snode->loc = N.loc; snode->temp = 0; }
    }
    dir_free(&sd); dir_free(&td);
    xc_sync();
    return 1;
}

int uno_exfat_mkdir(int vol, const char *path)
{
    xvol *v; xdir d; uint16_t leaf[256]; int nl; xinfo x;
    uint32_t c, s;
    if (vol < 0 || vol >= g_nx) return 0;
    v = &g_x[vol];
    if (!v->dev->write || !resolve(v, path, &d, leaf, &nl)) return 0;
    if (dir_find(v, &d, leaf, nl, &x)) { dir_free(&d); return 0; }
    c = bm_alloc(v, 0);
    if (!c) { dir_free(&d); return 0; }
    for (s = 0; s < c512(v); s++) {
        xline *l = xc_get(v->dev, clba(v, c) + s);
        if (l) { memset(l->buf, 0, SECT); l->dirty = 1; }
    }
    if (!set_create(v, &d, leaf, nl, 0x10, c, 1, csize(v), &x)) { bm_set(v, c, 0); dir_free(&d); return 0; }
    dir_free(&d);
    xc_sync();
    return 1;
}

struct uno_exfat_dir { int vol; xdir d; uint64_t i; };

uno_exfat_dir *uno_exfat_opendir(int vol, const char *path)
{
    xvol *v; uno_exfat_dir *dh;
    if (vol < 0 || vol >= g_nx) return 0;
    v = &g_x[vol];
    dh = (uno_exfat_dir *)calloc(1, sizeof *dh);
    if (!dh) return 0;
    dh->vol = vol;
    if (!path || !path[0] || ((path[0] == '\\' || path[0] == '/') && !path[1])) dir_root(v, &dh->d);
    else {
        xdir p; uint16_t leaf[256]; int nl; xinfo x;
        if (!resolve(v, path, &p, leaf, &nl) || !dir_find(v, &p, leaf, nl, &x) || !(x.attr & 0x10)) { dir_free(&p); free(dh); return 0; }
        dir_free(&p);
        dir_of(v, &x, &dh->d);
    }
    return dh;
}

int uno_exfat_readdir(uno_exfat_dir *dh, uno_fat_dirent *out)
{
    xvol *v;
    if (!dh) return 0;
    v = &g_x[dh->vol];
    while (dh->i < dh->d.len / 32) {
        uint64_t lba; uint16_t off; uint8_t *p; xinfo x;
        if (!dir_slot(v, &dh->d, dh->i, &lba, &off) || !(p = slot_ptr(v, lba, off, 0))) return 0;
        if (p[0] == 0x00) return 0;
        if (p[0] == 0x85 && set_read(v, &dh->d, dh->i, &x)) {
            uint32_t ts;
            dh->i += (uint64_t)x.loc.n;
            u16to8(x.name, x.nlen, out->name, sizeof out->name);
            out->is_dir = (x.attr & 0x10) != 0;
            out->size = out->is_dir ? 0 : x.len;
            p = slot_ptr(v, x.loc.lba[0], x.loc.off[0], 0);
            ts = p ? r32(p + 12) : 0;
            {   /* modified stamp -> seconds since 1970 */
                long long y = 1980 + (ts >> 25), m = (ts >> 21) & 15, d = (ts >> 16) & 31;
                if (ts && m >= 1 && m <= 12 && d >= 1) {
                    long long era, yoe, doy, doe;
                    y -= m <= 2; era = (y >= 0 ? y : y - 399) / 400; yoe = y - era * 400;
                    doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
                    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
                    out->mtime = (unsigned)((era * 146097 + doe - 719468) * 86400 +
                                 ((ts >> 11) & 31) * 3600 + ((ts >> 5) & 63) * 60 + (ts & 31) * 2);
                } else out->mtime = 0;
            }
            return 1;
        }
        dh->i++;
    }
    return 0;
}

void uno_exfat_closedir(uno_exfat_dir *dh) { if (dh) { dir_free(&dh->d); free(dh); } }
