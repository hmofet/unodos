/* ===========================================================================
 * ntfs.c - native NTFS, read-only (ntfs.h).
 *
 * Everything on an NTFS volume is a file in the Master File Table, including
 * the MFT itself (record 0), and a file is a set of ATTRIBUTES in its record:
 * $FILE_NAME, $DATA (the contents, resident in the record when small, else a
 * RUN LIST of extents on disk), and for a folder $INDEX_ROOT plus, once it
 * outgrows the record, $INDEX_ALLOCATION blocks ("INDX") and a $BITMAP saying
 * which blocks are in use. A file with too many attributes (a badly
 * fragmented large file) moves some into extension records named by an
 * $ATTRIBUTE_LIST. Every MFT record and index block carries an UPDATE SEQUENCE
 * ("fixups"): the last two bytes of each 512-byte stride are swapped for a
 * check value on disk and must be put back before the record is read.
 *
 * Written from the published on-disk format (the Linux-NTFS documentation
 * describes it; no code is taken from any implementation).
 * ======================================================================== */
#include "ntfs.h"
#include "blkdev.h"
#include "partwalk.h"
#include "uno_debug.h"
#include "string.h"
#include <stdint.h>
#include <stdlib.h>
#ifdef UNO_UUI
#include "../unosched/uno_task.h"
#endif

#define NMAXVOL 8
#define SECT    512
#define NBULK   64
#define NROOT   5                                   /* the root folder's record */

typedef struct { uint64_t vcn, lcn, len; int sparse; } nrun;
typedef struct {
    int      resident;
    uint8_t *res; uint32_t reslen;                  /* resident value (copied)   */
    nrun    *r; int nr, cap;
    uint64_t size, init;
    uint16_t flags;                                 /* compressed / encrypted    */
} nattr;

typedef struct {
    uno_bdev *dev;
    uint64_t  part;
    uint32_t  bps, csize, recsize, idxsize;
    nattr     mft;
    uint32_t  serial;
    char      label[64];
} nvol;

static nvol g_n[NMAXVOL];
static int  g_nn, g_ndone;
static uint8_t g_nbulk[NBULK * SECT] __attribute__((aligned(128)));

static uint16_t r16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t r32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t r64(const uint8_t *p) { return (uint64_t)r32(p) | (uint64_t)r32(p + 4) << 32; }

static void na_free(nattr *a) { free(a->res); free(a->r); memset(a, 0, sizeof *a); }

/* read `n` bytes at byte offset `off` of the volume (cluster-aligned callers
 * not required); 1 = ok */
static int vol_read(nvol *v, uint64_t off, void *buf, uint32_t n)
{
    uint8_t *o = (uint8_t *)buf;
    while (n) {
        uint64_t lba = v->part + off / SECT;
        uint32_t in = (uint32_t)(off % SECT), ns = (in + n + SECT - 1) / SECT, take;
        if (ns > NBULK) ns = NBULK;
        if (!v->dev->read(v->dev, lba, ns, g_nbulk)) return 0;
        take = ns * SECT - in;
        if (take > n) take = n;
        memcpy(o, g_nbulk + in, take);
        o += take; off += take; n -= take;
    }
    return 1;
}

/* bytes [off, off+n) of an attribute's value; beyond the initialized size and
 * in sparse runs the bytes are zero. Returns bytes, -1 on error. */
static long long na_read(nvol *v, nattr *a, uint64_t off, uint8_t *buf, uint64_t n)
{
    uint64_t done = 0;
    if (off >= a->size) return 0;
    if (n > a->size - off) n = a->size - off;
    if (a->resident) {
        uint64_t have = off < a->reslen ? a->reslen - off : 0, k = n < have ? n : have;
        if (k) memcpy(buf, a->res + off, (size_t)k);
        if (k < n) memset(buf + k, 0, (size_t)(n - k));
        return (long long)n;
    }
    while (done < n) {
        uint64_t pos = off + done, vcn = pos / v->csize, inc = pos % v->csize, k;
        int i, hit = -1;
#ifdef UNO_UUI
        if (uno_task_self()) uno_task_checkpoint();
#endif
        if (pos >= a->init) { memset(buf + done, 0, (size_t)(n - done)); return (long long)n; }
        for (i = 0; i < a->nr; i++)
            if (vcn >= a->r[i].vcn && vcn < a->r[i].vcn + a->r[i].len) { hit = i; break; }
        if (hit < 0) return done ? (long long)done : -1;
        k = (a->r[hit].vcn + a->r[hit].len - vcn) * v->csize - inc;
        if (k > n - done) k = n - done;
        if (pos + k > a->init) k = a->init - pos;
        if (k > (uint64_t)NBULK * SECT * 4) k = (uint64_t)NBULK * SECT * 4;
        if (a->r[hit].sparse) memset(buf + done, 0, (size_t)k);
        else if (!vol_read(v, (a->r[hit].lcn + (vcn - a->r[hit].vcn)) * v->csize + inc, buf + done, (uint32_t)k))
            return done ? (long long)done : -1;
        done += k;
    }
    return (long long)done;
}

static int fixup(uint8_t *rec, uint32_t size)
{
    uint16_t uo = r16(rec + 4), uc = r16(rec + 6), usn, i;
    if (uo + uc * 2u > size || uc < 1) return 0;
    usn = r16(rec + uo);
    for (i = 1; i < uc && (uint32_t)i * SECT <= size; i++) {
        uint8_t *end = rec + (uint32_t)i * SECT - 2;
        if (r16(end) != usn) return 0;
        end[0] = rec[uo + 2 * i]; end[1] = rec[uo + 2 * i + 1];
    }
    return 1;
}

/* decode a run list into a, VCNs starting at `vcn` */
static int runs_add(nattr *a, const uint8_t *p, const uint8_t *end, uint64_t vcn)
{
    int64_t lcn = 0;
    while (p < end && *p) {
        int ln = *p & 15, lo = *p >> 4, k;
        uint64_t len = 0; int64_t delta = 0;
        p++;
        if (ln < 1 || ln > 8 || lo > 8 || p + ln + lo > end) return 0;
        for (k = 0; k < ln; k++) len |= (uint64_t)p[k] << (8 * k);
        p += ln;
        if (lo) {
            for (k = 0; k < lo; k++) delta |= (int64_t)((uint64_t)p[k] << (8 * k));
            if (p[lo - 1] & 0x80) delta |= -((int64_t)1 << (8 * lo));    /* sign */
            p += lo;
            lcn += delta;
        }
        if (a->nr == a->cap) {
            int nc = a->cap ? a->cap * 2 : 8;
            nrun *r = (nrun *)realloc(a->r, (size_t)nc * sizeof *r);
            if (!r) return 0;
            a->r = r; a->cap = nc;
        }
        a->r[a->nr].vcn = vcn; a->r[a->nr].len = len;
        a->r[a->nr].lcn = (uint64_t)lcn; a->r[a->nr].sparse = lo == 0;
        a->nr++;
        vcn += len;
    }
    return 1;
}

/* take one attribute instance into a (first extent sets the sizes) */
static int attr_take(const uint8_t *at, nattr *a, int first)
{
    if (!at[8]) {                                   /* resident */
        uint32_t vl = r32(at + 16); uint16_t vo = r16(at + 20);
        a->resident = 1;
        a->res = (uint8_t *)malloc(vl ? vl : 1);
        if (!a->res) return 0;
        memcpy(a->res, at + vo, vl);
        a->reslen = vl; a->size = a->init = vl;
        a->flags = r16(at + 12);
        return 1;
    }
    if (first) {
        a->size = r64(at + 48); a->init = r64(at + 56);
        a->flags = r16(at + 12);
    }
    return runs_add(a, at + r16(at + 32), at + r32(at + 4), r64(at + 16));
}

static int name_is(const uint8_t *at, const uint16_t *nm, int nl)
{
    int i;
    if (at[9] != nl) return 0;
    for (i = 0; i < nl; i++) if (r16(at + r16(at + 10) + 2 * i) != nm[i]) return 0;
    return 1;
}

static int read_rec(nvol *v, uint64_t no, uint8_t *rec)
{
    if (na_read(v, &v->mft, no * v->recsize, rec, v->recsize) != (long long)v->recsize) return 0;
    if (memcmp(rec, "FILE", 4) || !fixup(rec, v->recsize)) return 0;
    return 1;
}

/* attribute `type` named nm (nl = 0 for unnamed) of record `no`, following an
 * attribute list if the record has one. 1 = found. */
static int get_attr(nvol *v, uint64_t no, uint32_t type, const uint16_t *nm, int nl, nattr *a, uint16_t *recflags)
{
    uint8_t *rec = (uint8_t *)malloc(v->recsize), *at, *end;
    int found = 0;
    nattr al; memset(&al, 0, sizeof al);
    memset(a, 0, sizeof *a);
    if (!rec) return 0;
    if (!read_rec(v, no, rec)) { free(rec); return 0; }
    if (recflags) *recflags = r16(rec + 22);
    end = rec + v->recsize;
    for (at = rec + r16(rec + 20); at + 16 <= end && r32(at) != 0xFFFFFFFFu && r32(at + 4) >= 16; at += r32(at + 4)) {
        if (r32(at) == 0x20) { attr_take(at, &al, 1); }
        else if (r32(at) == type && name_is(at, nm, nl) && !found) { found = attr_take(at, a, 1); }
    }
    if (al.size && type != 0x20) {                  /* the attribute list is the truth */
        uint8_t *lst = (uint8_t *)malloc((size_t)al.size), *p;
        uint8_t *ext = (uint8_t *)malloc(v->recsize);
        int first = 1;
        if (lst && ext && na_read(v, &al, 0, lst, al.size) == (long long)al.size) {
            na_free(a); memset(a, 0, sizeof *a); found = 0;
            for (p = lst; p + 26 <= lst + al.size && r16(p + 4) >= 26; p += r16(p + 4)) {
                uint64_t rn = r64(p + 16) & 0xFFFFFFFFFFFFull;
                uint16_t id = r16(p + 24);
                int i, ok = r32(p) == type && p[6] == nl;
                for (i = 0; ok && i < nl; i++) if (r16(p + p[7] + 2 * i) != nm[i]) ok = 0;
                if (!ok || !read_rec(v, rn, ext)) continue;
                for (at = ext + r16(ext + 20); at + 16 <= ext + v->recsize && r32(at) != 0xFFFFFFFFu && r32(at + 4) >= 16; at += r32(at + 4))
                    if (r32(at) == type && r16(at + 14) == id) {
                        if (attr_take(at, a, first)) { found = 1; first = 0; }
                        break;
                    }
            }
        }
        free(lst); free(ext);
    }
    na_free(&al);
    free(rec);
    return found;
}

/* ---- names --------------------------------------------------------------------- */
static uint16_t fold(uint16_t c)
{
    if (c >= 'A' && c <= 'Z') return (uint16_t)(c + 32);
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return (uint16_t)(c + 32);
    if (c >= 0x391 && c <= 0x3AB && c != 0x3A2) return (uint16_t)(c + 32);
    if (c >= 0x410 && c <= 0x42F) return (uint16_t)(c + 32);
    if (c >= 0x400 && c <= 0x40F) return (uint16_t)(c + 80);
    return c;
}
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
static void u16to8(const uint8_t *u, int n, char *out, int cap)
{
    int i, o = 0;
    for (i = 0; i < n; i++) {
        uint32_t c = r16(u + 2 * i);
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n) { c = 0x10000 + ((c - 0xD800) << 10) + (r16(u + 2 * (i + 1)) - 0xDC00); i++; }
        if (c < 0x80) { if (o + 1 >= cap) break; out[o++] = (char)c; }
        else if (c < 0x800) { if (o + 2 >= cap) break; out[o++] = (char)(0xC0 | (c >> 6)); out[o++] = (char)(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) { if (o + 3 >= cap) break; out[o++] = (char)(0xE0 | (c >> 12)); out[o++] = (char)(0x80 | ((c >> 6) & 0x3F)); out[o++] = (char)(0x80 | (c & 0x3F)); }
        else { if (o + 4 >= cap) break; out[o++] = (char)(0xF0 | (c >> 18)); out[o++] = (char)(0x80 | ((c >> 12) & 0x3F)); out[o++] = (char)(0x80 | ((c >> 6) & 0x3F)); out[o++] = (char)(0x80 | (c & 0x3F)); }
    }
    out[o] = 0;
}

/* ---- directory indexes ------------------------------------------------------------- */
static const uint16_t I30[4] = { '$', 'I', '3', '0' };

typedef struct {
    nvol    *v;
    nattr    root, alloc, bm;
    int      phase;                                 /* 0 root, 1 blocks, 2 done */
    uint32_t pos, blk;
    uint8_t *buf;                                   /* the current index block  */
    uint32_t bend;
} niter;

static int it_open(nvol *v, uint64_t dirrec, niter *it)
{
    uint16_t fl = 0;
    memset(it, 0, sizeof *it);
    it->v = v;
    if (!get_attr(v, dirrec, 0x90, I30, 4, &it->root, &fl) || !it->root.resident || !(fl & 2)) { na_free(&it->root); return 0; }
    get_attr(v, dirrec, 0xA0, I30, 4, &it->alloc, 0);
    get_attr(v, dirrec, 0xB0, I30, 4, &it->bm, 0);
    it->buf = (uint8_t *)malloc(v->idxsize);
    if (!it->buf) { na_free(&it->root); return 0; }
    it->pos = 16 + r32(it->root.res + 16);          /* index header at 16      */
    it->bend = 16 + r32(it->root.res + 16 + 4);
    return 1;
}
static void it_close(niter *it) { na_free(&it->root); na_free(&it->alloc); na_free(&it->bm); free(it->buf); }

/* the next index entry with a key: *e points at it (inside it's buffers) */
static int it_next(niter *it, const uint8_t **e)
{
    for (;;) {
        const uint8_t *base = it->phase == 0 ? it->root.res : it->buf;
        uint32_t limit = it->phase == 0 ? it->root.reslen : it->v->idxsize;
        if (it->phase == 2) return 0;
        if (it->phase == 1 && !it->bend) {          /* load the next in-use block */
            uint64_t nblk = it->alloc.size / it->v->idxsize;
            for (;;) {
                uint8_t byte = 0;
                if (it->blk >= nblk) { it->phase = 2; return 0; }
                if (it->bm.size && na_read(it->v, &it->bm, it->blk / 8, &byte, 1) == 1 && !((byte >> (it->blk % 8)) & 1)) { it->blk++; continue; }
                if (na_read(it->v, &it->alloc, (uint64_t)it->blk * it->v->idxsize, it->buf, it->v->idxsize) != (long long)it->v->idxsize ||
                    memcmp(it->buf, "INDX", 4) || !fixup(it->buf, it->v->idxsize)) { it->blk++; continue; }
                it->pos = 24 + r32(it->buf + 24);
                it->bend = 24 + r32(it->buf + 24 + 4);
                it->blk++;
                break;
            }
            continue;
        }
        if (it->pos + 16 > it->bend || it->pos + 16 > limit) {
            if (it->phase == 0) { it->phase = it->alloc.size ? 1 : 2; it->bend = 0; }
            else it->bend = 0;
            continue;
        }
        {
            const uint8_t *p = base + it->pos;
            uint16_t len = r16(p + 8), flags = r16(p + 12);
            if (len < 16) { it->pos = it->bend; continue; }
            it->pos += len;
            if (flags & 2) { it->pos = it->bend; continue; }      /* last entry: no key */
            if (r16(p + 10) < 66) continue;
            *e = p;
            return 1;
        }
    }
}

/* look a name up in a folder: the MFT record, or -1 */
static int64_t dir_lookup(nvol *v, uint64_t dirrec, const uint16_t *nm, int nl)
{
    niter it; const uint8_t *e; int64_t hit = -1;
    if (!it_open(v, dirrec, &it)) return -1;
    while (it_next(&it, &e)) {
        const uint8_t *k = e + 16;
        int n = k[64], i;
        if (n != nl) continue;
        for (i = 0; i < n; i++) if (fold(r16(k + 66 + 2 * i)) != fold(nm[i])) break;
        if (i == n) { hit = (int64_t)(r64(e) & 0xFFFFFFFFFFFFull); break; }
    }
    it_close(&it);
    return hit;
}

static int64_t resolve(nvol *v, const char *path)
{
    const char *seg = path;
    int64_t rec = NROOT;
    while (*seg == '\\' || *seg == '/') seg++;
    while (*seg) {
        const char *sl = seg; char part[256]; int pl = 0, n;
        uint16_t u[256];
        while (*sl && *sl != '\\' && *sl != '/') sl++;
        while (seg < sl) { if (pl >= 255) return -1; part[pl++] = *seg++; }
        part[pl] = 0;
        n = u8to16(part, u, 255);
        if (n <= 0) return -1;
        rec = dir_lookup(v, (uint64_t)rec, u, n);
        if (rec < 0) return -1;
        if (*sl) seg = sl + 1; else break;
        while (*seg == '\\' || *seg == '/') seg++;
    }
    return rec;
}

/* ---- mount --------------------------------------------------------------------- */
static int n_mount(uno_bdev *dev, unsigned long long first, unsigned long long sectors, void *ctx)
{
    uint8_t bs[SECT];
    nvol v; int8_t cr, ci;
    uint32_t spc;
    (void)ctx; (void)sectors;
    if (g_nn >= NMAXVOL || !dev->read(dev, first, 1, bs)) return 0;
    if (memcmp(bs + 3, "NTFS    ", 8) || bs[510] != 0x55 || bs[511] != 0xAA) return 0;
    memset(&v, 0, sizeof v);
    v.dev = dev; v.part = first;
    v.bps = r16(bs + 11);
    spc = bs[13] > 0x80 ? 1u << (256 - bs[13]) : bs[13];
    if (v.bps < 256 || v.bps > 4096 || !spc) return 0;
    v.csize = v.bps * spc;
    cr = (int8_t)bs[64]; ci = (int8_t)bs[68];
    v.recsize = cr < 0 ? 1u << (-cr) : (uint32_t)cr * v.csize;
    v.idxsize = ci < 0 ? 1u << (-ci) : (uint32_t)ci * v.csize;
    if (v.recsize < 512 || v.recsize > 65536 || v.idxsize < 512 || v.idxsize > 65536) return 0;
    v.serial = r32(bs + 72);
    {   /* bootstrap: record 0's $DATA is where every record lives */
        uint8_t *rec = (uint8_t *)malloc(v.recsize), *at;
        int ok = 0;
        if (!rec) return 0;
        if (vol_read(&v, r64(bs + 48) * v.csize, rec, v.recsize) && !memcmp(rec, "FILE", 4) && fixup(rec, v.recsize)) {
            for (at = rec + r16(rec + 20); at + 16 <= rec + v.recsize && r32(at) != 0xFFFFFFFFu && r32(at + 4) >= 16; at += r32(at + 4))
                if (r32(at) == 0x80 && at[9] == 0 && at[8]) { ok = attr_take(at, &v.mft, 1); break; }
        }
        free(rec);
        if (!ok) { na_free(&v.mft); return 0; }
    }
    g_n[g_nn] = v;
    {   /* the label: $Volume (record 3), $VOLUME_NAME */
        nattr a;
        if (get_attr(&g_n[g_nn], 3, 0x60, 0, 0, &a, 0) && a.resident)
            u16to8(a.res, (int)(a.reslen / 2), g_n[g_nn].label, sizeof g_n[g_nn].label);
        na_free(&a);
    }
    g_nn++;
    return 1;
}

void uno_ntfs_init(void)
{
    int i, n;
    if (g_ndone) return;
    g_ndone = 1;
    uno_blk_init();
    n = uno_blk_count();
    for (i = 0; i < n; i++) { uno_bdev *d = uno_blk_get(i); if (d) uno_part_walk(d, n_mount, 0); }
}
void uno_ntfs_remount(void)
{
    int i;
    for (i = 0; i < g_nn; i++) na_free(&g_n[i].mft);
    memset(g_n, 0, sizeof g_n);
    g_nn = 0; g_ndone = 0;
    uno_ntfs_init();
}
int uno_ntfs_volumes(void) { return g_nn; }
const char *uno_ntfs_label(int vol) { return vol >= 0 && vol < g_nn ? g_n[vol].label : ""; }
unsigned int uno_ntfs_serial(int vol) { return vol >= 0 && vol < g_nn ? g_n[vol].serial : 0; }

/* ---- files and folders ------------------------------------------------------------ */
struct uno_ntfs_file { nvol *v; nattr data; };

uno_ntfs_file *uno_ntfs_open(int vol, const char *path)
{
    nvol *v; int64_t rec; uno_ntfs_file *f; uint16_t fl = 0;
    if (vol < 0 || vol >= g_nn) return 0;
    v = &g_n[vol];
    rec = resolve(v, path);
    if (rec < 0) return 0;
    f = (uno_ntfs_file *)calloc(1, sizeof *f);
    if (!f) return 0;
    f->v = v;
    if (!get_attr(v, (uint64_t)rec, 0x80, 0, 0, &f->data, &fl) || (fl & 2) ||
        (f->data.flags & 0x4001)) {                 /* a folder, compressed or encrypted */
        na_free(&f->data); free(f); return 0;
    }
    return f;
}
void uno_ntfs_close(uno_ntfs_file *f) { if (f) { na_free(&f->data); free(f); } }
long long uno_ntfs_fsize(uno_ntfs_file *f) { return f ? (long long)f->data.size : -1; }
long uno_ntfs_pread(uno_ntfs_file *f, unsigned long long off, void *buf, long n)
{
    if (!f || n < 0) return -1;
    return (long)na_read(f->v, &f->data, off, (uint8_t *)buf, (uint64_t)n);
}

struct uno_ntfs_dir { niter it; };

uno_ntfs_dir *uno_ntfs_opendir(int vol, const char *path)
{
    nvol *v; int64_t rec; uno_ntfs_dir *d;
    if (vol < 0 || vol >= g_nn) return 0;
    v = &g_n[vol];
    rec = (!path || !path[0]) ? NROOT : resolve(v, path);
    if (rec < 0) return 0;
    d = (uno_ntfs_dir *)calloc(1, sizeof *d);
    if (!d) return 0;
    if (!it_open(v, (uint64_t)rec, &d->it)) { free(d); return 0; }
    return d;
}

int uno_ntfs_readdir(uno_ntfs_dir *d, uno_fat_dirent *out)
{
    const uint8_t *e;
    if (!d) return 0;
    while (it_next(&d->it, &e)) {
        const uint8_t *k = e + 16;
        uint64_t rec = r64(e) & 0xFFFFFFFFFFFFull;
        int n = k[64], ns = k[65];
        if (ns == 2) continue;                      /* the DOS twin of a long name */
        if (n == 1 && r16(k + 66) == '.') continue;
        if (rec < 24 && r16(k + 66) == '$') continue;          /* metadata files */
        u16to8(k + 66, n, out->name, sizeof out->name);
        out->is_dir = (r32(k + 56) & 0x10000000u) != 0;
        out->size = out->is_dir ? 0 : r64(k + 48);
        {   uint64_t t = r64(k + 24);               /* modified, 100 ns since 1601 */
            out->mtime = t > 116444736000000000ull ? (unsigned)((t - 116444736000000000ull) / 10000000ull) : 0; }
        return 1;
    }
    return 0;
}
void uno_ntfs_closedir(uno_ntfs_dir *d) { if (d) { it_close(&d->it); free(d); } }
