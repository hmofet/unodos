/* ===========================================================================
 * UnoDOS/pc64 - unified file system (see pc64_fs.h).
 *
 * Volume layering, in order:
 *   0                     the RAM disk (pc64_io.c: uno_ramfs_*)
 *   1 .. 1+nfat           NATIVE FAT16/32 mounts (fat.c over the block layer -
 *                         AHCI or firmware-sector transport; no firmware FAT
 *                         code in the path).  This is where an installed
 *                         UnoDOS lives - any FAT32 partition on any disk.
 *   1+nfat .. end         remaining firmware Simple-File-System volumes that
 *                         the native stack did NOT already mount (e.g. the boot
 *                         USB behind xHCI, which has no native block driver),
 *                         deduplicated against the native mounts by FAT serial.
 *
 * Read AND write.  Native FAT and the RAM disk are writable; firmware SFS is
 * read-only here (its write path stays in installer.c where it is proven).
 * Names are 8.3 in the root of each volume; the native FAT layer also accepts
 * backslash subdir paths for the app loader / font fallback.
 * ======================================================================== */
#include "pc64_fs.h"
#include "fat.h"
#include "blkdev.h"   /* uno_bdev.is_boot, for uno_fs_is_boot() */
#include "unoauto.h"     /* fs.read / fs.write tap points (no-op in prod) */
#ifdef UNO_EXFAT
#include "exfat.h"       /* files over 4 GiB (a build flag: exfat.h says why) */
#endif
#include "ntfs.h"        /* Windows disks, read-only */

/* pc64_io.c (RAM disk) */
int  uno_ramfs_count(void);
int  uno_ramfs_name(int idx, char *out, int max);
long uno_ramfs_read(const char *name, unsigned char *buf, long max);
long uno_ramfs_read_at(const char *name, long off, unsigned char *buf, long max);
long uno_ramfs_size(const char *name);
int  uno_ramfs_write(const char *name, const unsigned char *buf, long len);

/* uefi_main.c (EFI Simple File System) */
int  uno_efifs_volumes(void);
int  uno_efifs_snapshot(int vol, char (*names)[32], int maxn);
int  uno_efifs_snapshot_dir(int vol, const char *dir, char (*names)[32], int maxn);
long uno_efifs_read(int vol, const char *name, unsigned char *buf, long max);
long uno_efifs_read_at(int vol, const char *name, long off,
                       unsigned char *buf, long max);
long uno_efifs_write(int vol, const char *name, const unsigned char *buf, long len);
long uno_efifs_size(int vol, const char *name);
unsigned int uno_efifs_serial(int vol);          /* BPB volume id, 0 unknown  */

/* ---- volume map ----------------------------------------------------------- *
 * Built once: an ordered list of (kind, index) pairs.  kind 0 = RAM,
 * 1 = native FAT (index into fat.c), 2 = firmware SFS (index into efifs). */
#define KIND_RAM 0
#define KIND_FAT 1
#define KIND_FW  2
#define KIND_EXFAT 3     /* native exFAT (exfat.c), when built with UNO_EXFAT */
#define KIND_NTFS  4     /* native NTFS, read-only (ntfs.c)                   */
/* The two newer kinds answer the path-based calls below through their handle
 * operations (the gen_* helpers at the end of this file) rather than through a
 * per-call function of their own. */
static int  gen_kind(int vol);
static long gen_read_at(int vol, const char *name, long off, unsigned char *buf, long max);
static long gen_size(int vol, const char *name);
static int  gen_write(int vol, const char *name, const unsigned char *buf, long len);
static int  gen_list(int vol, const char *dir, char *names, int stride, int maxn, int files_only);
static int  gen_isdir(int vol, const char *path);
#define MAXMAP   20
static struct { int kind, idx; } g_map[MAXMAP];
static int g_nmap, g_mapped;

int uno_pc64_detached(void);                              /* uefi_main.c (M3)  */

static void build_map(void)
{
    int i, nfat, m = 0;
    if (g_mapped) return;
    g_mapped = 1;
    uno_fat_init();

    g_map[m].kind = KIND_RAM; g_map[m].idx = 0; m++;      /* volume 0 = RAM    */

    nfat = uno_fat_volumes();
    for (i = 0; i < nfat && m < MAXMAP; i++) { g_map[m].kind = KIND_FAT; g_map[m].idx = i; m++; }
#ifdef UNO_EXFAT
    uno_exfat_init();
    for (i = 0; i < uno_exfat_volumes() && m < MAXMAP; i++) { g_map[m].kind = KIND_EXFAT; g_map[m].idx = i; m++; }
#endif
    uno_ntfs_init();
    for (i = 0; i < uno_ntfs_volumes() && m < MAXMAP; i++) { g_map[m].kind = KIND_NTFS; g_map[m].idx = i; m++; }

    /* firmware SFS volumes exist only while boot services are live */
    if (!uno_pc64_detached()) {
        int nfw = uno_efifs_volumes();
        for (i = 0; i < nfw && m < MAXMAP; i++) {
            unsigned int fs = uno_efifs_serial(i);
            int dup = 0, j;
            if (fs) for (j = 0; j < nfat; j++) if (uno_fat_serial(j) == fs) { dup = 1; break; }
            if (dup) continue;                            /* same disk, native */
            g_map[m].kind = KIND_FW; g_map[m].idx = i; m++;
        }
    }
    g_nmap = m;
}

/* a firmware-SFS volume left in a stale map is unreachable once detached */
static int fw_dead(int vol)
{ return g_map[vol].kind == KIND_FW && uno_pc64_detached(); }

int uno_fs_volumes(void) { build_map(); return g_nmap; }

const char *uno_fs_volume_name(int vol)
{
    build_map();
    if (vol < 0 || vol >= g_nmap) return "?";
    switch (g_map[vol].kind) {
    case KIND_RAM: return "RAM";
    case KIND_FAT: { const char *l = uno_fat_label(g_map[vol].idx);
                     return (l && l[0] && l[0] != ' ') ? l : "Disk"; }
#ifdef UNO_EXFAT
    case KIND_EXFAT: { const char *l = uno_exfat_label(g_map[vol].idx); return l[0] ? l : "exFAT"; }
#endif
    case KIND_NTFS: { const char *l = uno_ntfs_label(g_map[vol].idx); return l[0] ? l : "NTFS"; }
    default:       return "USB";
    }
}

/* snapshot cache for a listing (RAM + native FAT list live; firmware cached) */
static char g_cache[64][32];
static int  g_cache_n, g_cache_vol = -2;

/* M3 detach: the device set changed under us - rebuild the volume map (the
 * caller already ran uno_blk_detach + uno_fat_remount) */
void uno_fs_remap(void)
{
    /* exFAT and NTFS lost their transport too: mount them again over the
     * current block devices (fat.c's caller already remounted FAT) */
#ifdef UNO_EXFAT
    uno_exfat_remount();
#endif
    uno_ntfs_remount();
    g_mapped = 0;
    g_cache_vol = -2;
    build_map();
}

int uno_fs_list_begin(int vol)
{
    build_map();
    if (vol < 0 || vol >= g_nmap || fw_dead(vol)) return 0;
    if (g_map[vol].kind == KIND_RAM) return uno_ramfs_count();
    if (g_map[vol].kind == KIND_FAT) {
        static char fn[64][13];
        int n = uno_fat_list(g_map[vol].idx, 0, fn, 64), i;
        for (i = 0; i < n && i < 64; i++) {
            int j; for (j = 0; j < 12 && fn[i][j]; j++) g_cache[i][j] = fn[i][j]; g_cache[i][j] = 0;
        }
        g_cache_n = n < 64 ? n : 64; g_cache_vol = vol;
        return g_cache_n;
    }
    if (gen_kind(vol)) {
        g_cache_n = gen_list(vol, "", &g_cache[0][0], 32, 64, 1);
        if (g_cache_n > 64) g_cache_n = 64;
        g_cache_vol = vol;
        return g_cache_n;
    }
    g_cache_vol = vol;
    g_cache_n = uno_efifs_snapshot(g_map[vol].idx, g_cache, 64);
    return g_cache_n;
}

/* List a SUBDIRECTORY.  uno_fs_list_begin/_get answer for a volume's ROOT only
 * (they pass dir = 0 below), which was fine while every consumer wanted the
 * root and wrong the moment the app registry needed APPS\.  Both backends could
 * already do it one layer down - uno_fat_list takes a directory and the
 * firmware SFS only needed an Open in front of its read loop.
 *
 * Writes at most `maxn` names into the CALLER's array (no shared snapshot
 * cache, so this cannot disturb a listing the Files window is walking) and
 * returns the TOTAL number of entries, which may be larger.  A caller that
 * silently truncated would report a missing app as "it never installed", so the
 * over-cap case is made visible rather than hidden.
 *
 * The RAM disk is flat and has no subdirectories: it answers 0. */
/* Copy one name into the caller's slot, truncating to what the slot holds
 * rather than to a width this file invented. */
static void put_name(char *dst, int cap, const char *src, int srcmax)
{
    int j = 0;
    if (cap <= 0) return;
    while (j < srcmax && j < cap - 1 && src[j]) { dst[j] = src[j]; j++; }
    dst[j] = 0;
}

/* THE CALLER SAYS HOW WIDE ITS SLOTS ARE.  This used to be char (*)[16], and
 * the width therefore lived in two headers - this one and the module's - that
 * the loader never compares, because it resolves exports BY NAME.  Two sides
 * disagreeing about a stride compiles clean on both and writes past the ends
 * of somebody's array at run time, which is the worst way for this to be
 * wrong.  With the stride passed in, a mismatch is not expressible.
 *
 * It also stops this seam being the thing that shortens a name: the EFI
 * backend has up to 31 characters to give and was handing over 15 of them. */
int uno_fs_list_dir(int vol, const char *dir, char *names, int stride, int maxn)
{
    build_map();
    if (vol < 0 || vol >= g_nmap || fw_dead(vol) || !dir || !*dir ||
        maxn < 0 || !names || stride < 2)
        return 0;
    if (g_map[vol].kind == KIND_RAM) {
        /* The RAM disk's namespace is flat, but a name may carry a path --
         * "APPS\X.UNO" is exactly how a module pushed over URC lands, and
         * mod_read opens it by that full name. So a directory listing here
         * is a prefix match: every name under dir\ with no further separator,
         * reported without the prefix, case-insensitively as FAT would.
         * Before this the RAM disk answered every caller with 0, which made
         * a pushed module loadable by name and invisible to the app scan:
         * a launcher row for it could never exist, and `launch <id>` said
         * "no-app" for a file that was there. Additive: the other volume
         * kinds are untouched, and a RAM disk with no such names still
         * lists nothing. */
        int n = uno_ramfs_count(), i, k = 0, dl = 0;
        while (dir[dl]) dl++;
        for (i = 0; i < n; i++) {
            char nm[32]; int j;
            if (!uno_ramfs_name(i, nm, (int)sizeof nm)) continue;
            for (j = 0; j < dl; j++) {
                char a = nm[j], b = dir[j];
                if (a >= 'a' && a <= 'z') a = (char)(a - 32);
                if (b >= 'a' && b <= 'z') b = (char)(b - 32);
                if (a == '/') a = '\\';
                if (b == '/') b = '\\';
                if (a != b) break;
            }
            if (j < dl || (nm[dl] != '\\' && nm[dl] != '/') || !nm[dl + 1]) continue;
            for (j = dl + 1; nm[j]; j++)
                if (nm[j] == '\\' || nm[j] == '/') break;
            if (nm[j]) continue;                 /* deeper than one level */
            if (k < maxn) put_name(names + (long)k * stride, stride, nm + dl + 1, 31);
            k++;
        }
        return k;
    }
    if (g_map[vol].kind == KIND_FAT) {
        static char fn[64][13];
        int n = uno_fat_list(g_map[vol].idx, dir, fn, 64), i;
        for (i = 0; i < n && i < 64 && i < maxn; i++)
            put_name(names + (long)i * stride, stride, fn[i], 12);
        return n;
    }
    if (gen_kind(vol)) return gen_list(vol, dir, names, stride, maxn, 1);
    {
        static char en[64][32];
        int n = uno_efifs_snapshot_dir(g_map[vol].idx, dir, en, 64), i;
        for (i = 0; i < n && i < 64 && i < maxn; i++)
            put_name(names + (long)i * stride, stride, en[i], 31);
        return n;
    }
}

int uno_fs_list_get(int vol, int idx, char *name, int max)
{
    build_map();
    if (max <= 0 || vol < 0 || vol >= g_nmap) return 0;
    if (g_map[vol].kind == KIND_RAM) return uno_ramfs_name(idx, name, max);
    if (vol != g_cache_vol || idx < 0 || idx >= g_cache_n) return 0;
    { int j; for (j = 0; j < max - 1 && g_cache[idx][j]; j++) name[j] = g_cache[idx][j]; name[j] = 0; }
    return 1;
}

long uno_fs_read(int vol, const char *name, unsigned char *buf, long max)
{
    return uno_fs_read_at(vol, name, 0, buf, max);
}

/* Read from byte `off`.  Media files are far larger than anything the port
 * wants resident, so the audio decoders stream through this instead of
 * slurping whole files; every backend has a real seek behind it. */
long uno_fs_read_at(int vol, const char *name, long off,
                    unsigned char *buf, long max)
{
    { UnoAutoFsEv ev; ev.vol = vol; ev.path = name; ev.len = max;
      unoauto_hook_fire("fs.read", &ev); }
    build_map();
    if (vol < 0 || vol >= g_nmap || fw_dead(vol)) return -1;
    if (g_map[vol].kind == KIND_RAM) return uno_ramfs_read_at(name, off, buf, max);
    if (g_map[vol].kind == KIND_FAT) return uno_fat_read_at(g_map[vol].idx, name, off, buf, max);
    if (gen_kind(vol)) return gen_read_at(vol, name, off, buf, max);
    return uno_efifs_read_at(g_map[vol].idx, name, off, buf, max);
}

long uno_fs_size(int vol, const char *name)
{
    build_map();
    if (vol < 0 || vol >= g_nmap || fw_dead(vol)) return -1;
    if (g_map[vol].kind == KIND_RAM) return uno_ramfs_size(name);
    if (g_map[vol].kind == KIND_FAT) return uno_fat_size(g_map[vol].idx, name);
    if (gen_kind(vol)) return gen_size(vol, name);
    return uno_efifs_size(g_map[vol].idx, name);
}

/* write a file to a volume's root; 1 on success, 0 if the volume is read-only
 * or the write failed.  RAM disk + native FAT are writable; firmware SFS is not. */
int uno_fs_write(int vol, const char *name, const unsigned char *buf, long len)
{
    { UnoAutoFsEv ev; ev.vol = vol; ev.path = name; ev.len = len;
      unoauto_hook_fire("fs.write", &ev); }
    build_map();
    if (vol < 0 || vol >= g_nmap) return 0;
    if (g_map[vol].kind == KIND_RAM) return uno_ramfs_write(name, buf, len);
    if (g_map[vol].kind == KIND_FAT) return uno_fat_write(g_map[vol].idx, name, buf, len);
    if (gen_kind(vol)) return gen_write(vol, name, buf, len);
    /* firmware SFS: writable while boot services are live (dead after detach).
     * This is how an ATTACHED machine writes its USB stick - the A/B OS-update
     * path in the remote channel. */
    if (fw_dead(vol)) return 0;
    return uno_efifs_write(g_map[vol].idx, name, buf, len) ? 1 : 0;
}

int uno_fs_writable(int vol)
{
    build_map();
    if (vol < 0 || vol >= g_nmap) return 0;
    if (g_map[vol].kind == KIND_FW) return !fw_dead(vol);   /* fw SFS: RW while attached */
#ifdef UNO_EXFAT
    if (g_map[vol].kind == KIND_EXFAT) return uno_exfat_writable(g_map[vol].idx);
#endif
    return g_map[vol].kind == KIND_RAM || g_map[vol].kind == KIND_FAT;
}

/* create one directory (its parent must already exist).  Native FAT only:
 * the RAM disk is flat (no subdirs) and the firmware SFS mkdir path is not
 * exposed here.  1 on success, 0 otherwise - see uno_fat_mkdir (fat.c). */
int uno_fs_mkdir(int vol, const char *path)
{
    build_map();
    if (vol < 0 || vol >= g_nmap) return 0;
    if (g_map[vol].kind == KIND_FAT) return uno_fat_mkdir(g_map[vol].idx, path);
#ifdef UNO_EXFAT
    if (g_map[vol].kind == KIND_EXFAT) return uno_exfat_mkdir(g_map[vol].idx, path);
#endif
    return 0;
}

/* 1 if `path` names an existing directory (native FAT only) - a plain file and
 * a missing name both answer 0.  Used to make `mkdir` idempotent over the
 * remote link, and by the Office suite's Open dialog to tell a folder from a
 * document.
 *
 * This used to ask uno_fat_list_ex whether listing `path` returned >= 0, which
 * it ALWAYS does: its return is an entry count, so a file scored 0 exactly
 * like an empty directory and the predicate was true for everything on a FAT
 * volume.  Two things were broken by that and are fixed here: the Open dialog
 * sorted every document into the folder group and suffixed it with '\', so a
 * click selected nothing openable; and the remote `mkdir` verb reported
 * "exists" for a path it had never created. */
int uno_fs_isdir(int vol, const char *path)
{
    build_map();
    if (vol < 0 || vol >= g_nmap) return 0;
    if (g_map[vol].kind == KIND_FAT) return uno_fat_isdir(g_map[vol].idx, path);
    if (gen_kind(vol)) return gen_isdir(vol, path);
    return 0;
}

/* the block device backing a volume, as an opaque handle (native FAT only, else
 * 0).  Stable across a remount, so a caller can match a freshly-formatted
 * target volume to the disk it armed.  Returned as void* to keep blkdev.h out
 * of this header. */
void *uno_fs_vol_bdev(int vol)
{
    build_map();
    if (vol < 0 || vol >= g_nmap || g_map[vol].kind != KIND_FAT) return 0;
    return (void *)uno_fat_dev(g_map[vol].idx);
}

/* Recursively clone every file + directory from src_vol's root onto dst_vol
 * (both native FAT).  `scratch`/`cap` is the per-file copy buffer supplied by
 * the caller (must be >= the largest source file).  Returns the number of files
 * copied, or a negative error (-2 a directory has too many entries, -3 the tree
 * is too deep/wide, -4 a file exceeds the buffer, -5/-6 read/write failure) -
 * never a silent partial copy.  *out_bytes (nullable) gets the total bytes.
 * Iterative BFS with bounded, stack-local work state (no recursion, no BSS). */
int uno_fs_copytree(int src_vol, int dst_vol, unsigned char *scratch, long cap,
                    long *out_bytes)
{
    int sfat, dfat, head = 0, tail = 0, files = 0;
    long bytes = 0;
    char dq[32][96];                 /* BFS queue of source subdirectory paths  */
    uno_fat_entry ents[64];          /* one directory's entries at a time       */
    build_map();
    sfat = uno_fs_fat_index(src_vol);
    dfat = uno_fs_fat_index(dst_vol);
    if (sfat < 0 || dfat < 0 || !scratch || cap <= 0) return -1;

    dq[tail][0] = 0; tail++;         /* seed with the root ("") */
    while (head < tail) {
        char dir[96];
        const char *listdir;
        int n, i, k;
        for (k = 0; dq[head][k] && k < 95; k++) dir[k] = dq[head][k];
        dir[k] = 0; head++;
        listdir = dir[0] ? dir : 0;      /* NULL = root, per dir_locate (fat.c) */
        n = uno_fat_list_ex(sfat, listdir, ents, 64);
        if (n > 64) return -2;                    /* directory too large         */
        for (i = 0; i < n; i++) {
            char path[96];
            const char *s;
            long got;
            k = 0;
            for (s = dir; *s && k < 95; ) path[k++] = *s++;
            if (k == 0 || path[k - 1] != '\\') { if (k < 95) path[k++] = '\\'; }
            for (s = ents[i].name; *s && k < 95; ) path[k++] = *s++;
            path[k] = 0;
            if (ents[i].is_dir) {
                uno_fat_mkdir(dfat, path);        /* harmless if it already exists */
                if (tail >= 32) return -3;        /* queue full: tree too wide/deep */
                for (k = 0; path[k] && k < 95; k++) dq[tail][k] = path[k];
                dq[tail][k] = 0; tail++;
            } else {
                if (ents[i].size > cap) return -4;
                got = uno_fat_read(sfat, path, scratch, cap);
                if (got < 0) return -5;
                if (!uno_fat_write(dfat, path, scratch, got)) return -6;
                bytes += got; files++;
            }
        }
    }
    if (out_bytes) *out_bytes = bytes;
    return files;
}

/* what backs a volume: KIND_RAM / KIND_FAT / KIND_FW / KIND_EXFAT (3) /
 * KIND_NTFS (4), or -1 for a bad index */
int uno_fs_kind(int vol)
{
    build_map();
    if (vol < 0 || vol >= g_nmap) return -1;
    return g_map[vol].kind;
}

/* fat.c volume index behind a native-FAT volume (for the richer uno_fat_*
 * calls - subdirs, mkdir, rename); -1 unless uno_fs_kind(vol) == 1 */
int uno_fs_fat_index(int vol)
{
    build_map();
    if (vol < 0 || vol >= g_nmap || g_map[vol].kind != KIND_FAT) return -1;
    return g_map[vol].idx;
}

/* Is this volume on the boot disk?  Only a native-FAT volume can be: the RAM
 * disk is not a disk, and a firmware-SFS volume is gone the moment we detach. */
int uno_fs_is_boot(int vol)
{
    struct uno_bdev *d;
    build_map();
    if (vol < 0 || vol >= g_nmap || g_map[vol].kind != KIND_FAT) return 0;
    d = uno_fat_dev(g_map[vol].idx);
    return d && d->is_boot;
}

/* Where persistent state belongs; the reasoning is in the header, and it is
 * the expensive kind. */
int uno_fs_pref_vol(void)
{
    int n = uno_fs_volumes(), v;
    for (v = 1; v < n; v++)
        if (uno_fs_kind(v) == 1 && uno_fs_writable(v) && uno_fs_is_boot(v)) return v;
    for (v = 1; v < n; v++) if (uno_fs_kind(v) == 1 && uno_fs_writable(v)) return v;
    for (v = 1; v < n; v++) if (uno_fs_writable(v)) return v;
    return (n > 0 && uno_fs_writable(0)) ? 0 : -1;
}

/* ===========================================================================
 * Files by handle (pc64_fs.h). Added 2026-11-27 for the Mammoth port, and
 * for every app that streams: the media players' seeks, a download written as
 * it arrives, an installer copy that need not hold a whole file.
 *
 * Each volume kind answers through a table of operations. The calls above
 * still switch on the kind in every function, and keep doing so; the handle
 * calls go through `uno_fsops`, so a new filesystem (exFAT, NTFS, plan step 5)
 * arrives as one more table, not as one more arm in every switch.
 *
 *   native FAT     everything (fat.h "Files by handle")
 *   RAM disk       read and write handles over a private copy, written back at
 *                  fsync/close. No replace, no remove, no TEMP: the RAM disk
 *                  has no delete. Two handles on one RAM file do not share.
 *   firmware SFS   read-only handles, while boot services last
 *
 * OWNERSHIP. A handle records the address of the code that opened it, so a
 * module that fails or is unloaded has its handles closed for it
 * (uno_fs_close_range, called by the shell and the loader).
 * ======================================================================== */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

typedef struct uno_fsops {
    void     *(*open)(int idx, const char *path, int mode);
    void      (*close)(void *h);
    long long (*fsize)(void *h);
    long      (*pread)(void *h, unsigned long long off, void *buf, long n);
    long      (*pwrite)(void *h, unsigned long long off, const void *buf, long n);
    int       (*ftruncate)(void *h, unsigned long long size);
    int       (*fsync)(void *h);
    int       (*replace)(int idx, const char *from, const char *to);
    int       (*remove)(int idx, const char *path);
    long long (*free_bytes)(int idx);
    void     *(*opendir)(int idx, const char *path);
    int       (*readdir)(void *d, uno_dirent *out);
    void      (*closedir)(void *d);
} uno_fsops;

struct uno_file { const uno_fsops *ops; void *h; const void *owner; struct uno_file *next; };
struct uno_dir  { const uno_fsops *ops; void *d; const void *owner; struct uno_dir *next; };
static struct uno_file *g_files;
static struct uno_dir  *g_dirs;

/* ---- native FAT ------------------------------------------------------------- */
static void *fo_open(int i, const char *p, int m) { return uno_fat_open(i, p, m); }
static void  fo_close(void *h) { uno_fat_close((uno_fat_file *)h); }
static long long fo_fsize(void *h) { return uno_fat_fsize((uno_fat_file *)h); }
static long  fo_pread(void *h, unsigned long long o, void *b, long n) { return uno_fat_pread((uno_fat_file *)h, o, b, n); }
static long  fo_pwrite(void *h, unsigned long long o, const void *b, long n) { return uno_fat_pwrite((uno_fat_file *)h, o, b, n); }
static int   fo_trunc(void *h, unsigned long long s) { return uno_fat_ftruncate((uno_fat_file *)h, s); }
static int   fo_sync(void *h) { return uno_fat_fsync((uno_fat_file *)h); }
static void *fo_opendir(int i, const char *p) { return uno_fat_opendir(i, p); }
static int   fo_readdir(void *d, uno_dirent *o)
{
    uno_fat_dirent e;
    if (!uno_fat_readdir((uno_fat_dir *)d, &e)) return 0;
    memcpy(o->name, e.name, sizeof o->name);
    o->size = e.size; o->is_dir = e.is_dir; o->mtime = e.mtime;
    return 1;
}
static void  fo_closedir(void *d) { uno_fat_closedir((uno_fat_dir *)d); }
static const uno_fsops k_fat_ops = {
    fo_open, fo_close, fo_fsize, fo_pread, fo_pwrite, fo_trunc, fo_sync,
    uno_fat_replace, uno_fat_remove, uno_fat_free_bytes,
    fo_opendir, fo_readdir, fo_closedir
};

/* ---- RAM disk ------------------------------------------------------------------ */
typedef struct { char name[32]; unsigned char *buf; long len, cap; int rw, dirty; } ramh;
static const char *base_name(const char *p)
{
    const char *b = p;
    for (; *p; p++) if (*p == '\\' || *p == '/') b = p + 1;
    return b;
}
static void *ro_open(int i, const char *p, int m)
{
    ramh *h; long n;
    const char *nm = base_name(p);
    (void)i;
    if ((m & UNO_O_TEMP) || strlen(nm) >= sizeof h->name) return 0;
    n = uno_ramfs_size(nm);
    if (n < 0 && !((m & UNO_O_RDWR) && (m & UNO_O_CREATE))) return 0;
    h = (ramh *)calloc(1, sizeof *h);
    if (!h) return 0;
    strcpy(h->name, nm);
    h->rw = (m & UNO_O_RDWR) != 0;
    if (n > 0 && !(h->rw && (m & UNO_O_TRUNC))) {
        h->buf = (unsigned char *)malloc((size_t)n);
        if (!h->buf || uno_ramfs_read(nm, h->buf, n) != n) { free(h->buf); free(h); return 0; }
        h->len = h->cap = n;
    }
    if (n < 0 || (h->rw && (m & UNO_O_TRUNC))) h->dirty = 1;
    return h;
}
static int ro_sync(void *v)
{
    ramh *h = (ramh *)v;
    if (!h->rw || !h->dirty) return 1;
    if (!uno_ramfs_write(h->name, h->buf ? h->buf : (const unsigned char *)"", h->len)) return 0;
    h->dirty = 0;
    return 1;
}
static void ro_close(void *v) { ramh *h = (ramh *)v; ro_sync(h); free(h->buf); free(h); }
static long long ro_fsize(void *v) { return ((ramh *)v)->len; }
static long ro_pread(void *v, unsigned long long o, void *b, long n)
{
    ramh *h = (ramh *)v;
    if (n < 0) return -1;
    if (o >= (unsigned long long)h->len) return 0;
    if ((unsigned long long)n > (unsigned long long)h->len - o) n = (long)(h->len - (long)o);
    memcpy(b, h->buf + o, (size_t)n);
    return n;
}
static int ro_grow(ramh *h, long size)
{
    if (size > h->cap) {
        long c = h->cap ? h->cap : 4096;
        unsigned char *nb;
        while (c < size) { if (c > 0x3FFFFFFF) return 0; c *= 2; }
        nb = (unsigned char *)realloc(h->buf, (size_t)c);
        if (!nb) return 0;
        memset(nb + h->cap, 0, (size_t)(c - h->cap));
        h->buf = nb; h->cap = c;
    }
    if (size > h->len) { memset(h->buf + h->len, 0, (size_t)(size - h->len)); h->len = size; }
    return 1;
}
static long ro_pwrite(void *v, unsigned long long o, const void *b, long n)
{
    ramh *h = (ramh *)v;
    if (!h->rw || n < 0 || o + (unsigned long long)n > 0x7FFFFFFFull) return -1;
    if (!ro_grow(h, (long)o + n)) return -1;
    memcpy(h->buf + o, b, (size_t)n);
    h->dirty = 1;
    return n;
}
static int ro_trunc(void *v, unsigned long long s)
{
    ramh *h = (ramh *)v;
    if (!h->rw || s > 0x7FFFFFFFull) return 0;
    if ((long)s > h->len) { if (!ro_grow(h, (long)s)) return 0; }
    else h->len = (long)s;
    h->dirty = 1;
    return 1;
}
static int  ro_noop2(int i, const char *a, const char *b) { (void)i; (void)a; (void)b; return 0; }
static int  ro_noop1(int i, const char *a) { (void)i; (void)a; return 0; }
static long long ro_free(int i) { (void)i; return -1; }
typedef struct { int i, n; } ramd;
static void *ro_opendir(int i, const char *p)
{
    ramd *d;
    (void)i;
    if (p && p[0] && !((p[0] == '\\' || p[0] == '/') && !p[1])) return 0;   /* flat */
    d = (ramd *)calloc(1, sizeof *d);
    if (d) d->n = uno_ramfs_count();
    return d;
}
static int ro_readdir(void *v, uno_dirent *o)
{
    ramd *d = (ramd *)v;
    if (d->i >= d->n) return 0;
    memset(o, 0, sizeof *o);
    uno_ramfs_name(d->i++, o->name, (int)sizeof o->name);
    o->size = (unsigned long long)uno_ramfs_size(o->name);
    return 1;
}
static void ro_closedir(void *d) { free(d); }
static const uno_fsops k_ram_ops = {
    ro_open, ro_close, ro_fsize, ro_pread, ro_pwrite, ro_trunc, ro_sync,
    ro_noop2, ro_noop1, ro_free, ro_opendir, ro_readdir, ro_closedir
};

/* ---- firmware Simple File System: read-only ---------------------------------- */
typedef struct { int idx; char path[128]; long long size; } fwh;
static void *fw_open(int i, const char *p, int m)
{
    fwh *h; long n;
    if (m & (UNO_O_RDWR | UNO_O_TEMP) || strlen(p) >= sizeof h->path) return 0;
    n = uno_efifs_size(i, p);
    if (n < 0) return 0;
    h = (fwh *)calloc(1, sizeof *h);
    if (!h) return 0;
    h->idx = i; strcpy(h->path, p); h->size = n;
    return h;
}
static void fw_close(void *h) { free(h); }
static long long fw_fsize(void *h) { return ((fwh *)h)->size; }
static long fw_pread(void *v, unsigned long long o, void *b, long n)
{
    fwh *h = (fwh *)v;
    if (uno_pc64_detached()) return -1;
    if (o >= (unsigned long long)h->size) return 0;
    if (o > 0x7FFFFFFFull) return -1;
    return uno_efifs_read_at(h->idx, h->path, (long)o, (unsigned char *)b, n);
}
static long fw_pwrite(void *h, unsigned long long o, const void *b, long n) { (void)h; (void)o; (void)b; (void)n; return -1; }
static int  fw_trunc(void *h, unsigned long long s) { (void)h; (void)s; return 0; }
static int  fw_sync(void *h) { (void)h; return 1; }
typedef struct { char (*names)[32]; int i, n, idx; char dir[96]; } fwd;
static void *fw_opendir(int i, const char *p)
{
    fwd *d = (fwd *)calloc(1, sizeof *d);
    if (!d) return 0;
    d->names = (char (*)[32])malloc(256 * 32);
    if (!d->names) { free(d); return 0; }
    d->idx = i;
    if (p && p[0] && strlen(p) < sizeof d->dir) strcpy(d->dir, p);
    d->n = d->dir[0] ? uno_efifs_snapshot_dir(i, d->dir, d->names, 256)
                     : uno_efifs_snapshot(i, d->names, 256);
    if (d->n > 256) d->n = 256;
    return d;
}
static int fw_readdir(void *v, uno_dirent *o)
{
    fwd *d = (fwd *)v;
    char path[160];
    long sz;
    if (d->i >= d->n) return 0;
    memset(o, 0, sizeof *o);
    memcpy(o->name, d->names[d->i], 32); o->name[31] = 0;
    d->i++;
    snprintf(path, sizeof path, "%s%s%s", d->dir, d->dir[0] ? "\\" : "", o->name);
    sz = uno_efifs_size(d->idx, path);
    o->size = sz > 0 ? (unsigned long long)sz : 0;
    return 1;
}
static void fw_closedir(void *v) { fwd *d = (fwd *)v; free(d->names); free(d); }
static const uno_fsops k_fw_ops = {
    fw_open, fw_close, fw_fsize, fw_pread, fw_pwrite, fw_trunc, fw_sync,
    ro_noop2, ro_noop1, ro_free, fw_opendir, fw_readdir, fw_closedir
};

#ifdef UNO_EXFAT
/* ---- native exFAT --------------------------------------------------------------- */
static void *xo_open(int i, const char *p, int m) { return uno_exfat_open(i, p, m); }
static void  xo_close(void *h) { uno_exfat_close((uno_exfat_file *)h); }
static long long xo_fsize(void *h) { return uno_exfat_fsize((uno_exfat_file *)h); }
static long  xo_pread(void *h, unsigned long long o, void *b, long n) { return uno_exfat_pread((uno_exfat_file *)h, o, b, n); }
static long  xo_pwrite(void *h, unsigned long long o, const void *b, long n) { return uno_exfat_pwrite((uno_exfat_file *)h, o, b, n); }
static int   xo_trunc(void *h, unsigned long long s) { return uno_exfat_ftruncate((uno_exfat_file *)h, s); }
static int   xo_sync(void *h) { return uno_exfat_fsync((uno_exfat_file *)h); }
static void *xo_opendir(int i, const char *p) { return uno_exfat_opendir(i, p); }
static int   xo_readdir(void *d, uno_dirent *o)
{
    uno_fat_dirent e;
    if (!uno_exfat_readdir((uno_exfat_dir *)d, &e)) return 0;
    memcpy(o->name, e.name, sizeof o->name);
    o->size = e.size; o->is_dir = e.is_dir; o->mtime = e.mtime;
    return 1;
}
static void  xo_closedir(void *d) { uno_exfat_closedir((uno_exfat_dir *)d); }
static const uno_fsops k_exfat_ops = {
    xo_open, xo_close, xo_fsize, xo_pread, xo_pwrite, xo_trunc, xo_sync,
    uno_exfat_replace, uno_exfat_remove, uno_exfat_free_bytes,
    xo_opendir, xo_readdir, xo_closedir
};
#endif

/* ---- native NTFS: read-only ------------------------------------------------------- */
static void *no_open(int i, const char *p, int m)
{ return (m & (UNO_O_RDWR | UNO_O_TEMP)) ? 0 : (void *)uno_ntfs_open(i, p); }
static void  no_close(void *h) { uno_ntfs_close((uno_ntfs_file *)h); }
static long long no_fsize(void *h) { return uno_ntfs_fsize((uno_ntfs_file *)h); }
static long  no_pread(void *h, unsigned long long o, void *b, long n) { return uno_ntfs_pread((uno_ntfs_file *)h, o, b, n); }
static void *no_opendir(int i, const char *p) { return uno_ntfs_opendir(i, p); }
static int   no_readdir(void *d, uno_dirent *o)
{
    uno_fat_dirent e;
    if (!uno_ntfs_readdir((uno_ntfs_dir *)d, &e)) return 0;
    memcpy(o->name, e.name, sizeof o->name);
    o->size = e.size; o->is_dir = e.is_dir; o->mtime = e.mtime;
    return 1;
}
static void  no_closedir(void *d) { uno_ntfs_closedir((uno_ntfs_dir *)d); }
static const uno_fsops k_ntfs_ops = {
    no_open, no_close, no_fsize, no_pread, fw_pwrite, fw_trunc, fw_sync,
    ro_noop2, ro_noop1, ro_free, no_opendir, no_readdir, no_closedir
};

static const uno_fsops *vol_ops(int vol, int *idx)
{
    build_map();
    if (vol < 0 || vol >= g_nmap || fw_dead(vol)) return 0;
    *idx = g_map[vol].idx;
    switch (g_map[vol].kind) {
    case KIND_RAM: return &k_ram_ops;
    case KIND_FAT: return &k_fat_ops;
#ifdef UNO_EXFAT
    case KIND_EXFAT: return &k_exfat_ops;
#endif
    case KIND_NTFS: return &k_ntfs_ops;
    default:       return &k_fw_ops;
    }
}

/* ---- the calls ------------------------------------------------------------------ */
static uno_file *file_open_from(const void *owner, int vol, const char *path, int mode)
{
    int idx; const uno_fsops *o = vol_ops(vol, &idx);
    uno_file *f; void *h;
    if (!o || !path) return 0;
    { UnoAutoFsEv ev; ev.vol = vol; ev.path = path; ev.len = mode;
      unoauto_hook_fire("fs.open", &ev); }
    h = o->open(idx, path, mode);
    if (!h) return 0;
    f = (uno_file *)malloc(sizeof *f);
    if (!f) { o->close(h); return 0; }
    f->ops = o; f->h = h; f->owner = owner;
    f->next = g_files; g_files = f;
    return f;
}
__attribute__((noinline)) uno_file *uno_fs_open(int vol, const char *path, int mode)
{
    return file_open_from(__builtin_return_address(0), vol, path, mode);
}

void uno_fs_close(uno_file *f)
{
    uno_file **pp;
    if (!f) return;
    for (pp = &g_files; *pp; pp = &(*pp)->next) if (*pp == f) { *pp = f->next; break; }
    f->ops->close(f->h);
    free(f);
}

long long uno_fs_fsize(uno_file *f) { return f ? f->ops->fsize(f->h) : -1; }
long uno_fs_pread(uno_file *f, unsigned long long off, void *buf, long n)
{ return f && buf ? f->ops->pread(f->h, off, buf, n) : -1; }
long uno_fs_pwrite(uno_file *f, unsigned long long off, const void *buf, long n)
{ return f && buf ? f->ops->pwrite(f->h, off, buf, n) : -1; }
int uno_fs_ftruncate(uno_file *f, unsigned long long size) { return f ? f->ops->ftruncate(f->h, size) : 0; }
int uno_fs_fsync(uno_file *f) { return f ? f->ops->fsync(f->h) : 0; }

int uno_fs_replace(int vol, const char *from, const char *to)
{
    int idx; const uno_fsops *o = vol_ops(vol, &idx);
    return o && from && to ? o->replace(idx, from, to) : 0;
}
int uno_fs_remove(int vol, const char *path)
{
    int idx; const uno_fsops *o = vol_ops(vol, &idx);
    return o && path ? o->remove(idx, path) : 0;
}
long long uno_fs_free_bytes(int vol)
{
    int idx; const uno_fsops *o = vol_ops(vol, &idx);
    return o ? o->free_bytes(idx) : -1;
}

__attribute__((noinline)) uno_dir *uno_fs_opendir(int vol, const char *path)
{
    int idx; const uno_fsops *o = vol_ops(vol, &idx);
    uno_dir *d; void *h;
    if (!o) return 0;
    h = o->opendir(idx, path ? path : "");
    if (!h) return 0;
    d = (uno_dir *)malloc(sizeof *d);
    if (!d) { o->closedir(h); return 0; }
    d->ops = o; d->d = h; d->owner = __builtin_return_address(0);
    d->next = g_dirs; g_dirs = d;
    return d;
}
int uno_fs_readdir(uno_dir *d, uno_dirent *out) { return d && out ? d->ops->readdir(d->d, out) : 0; }
void uno_fs_closedir(uno_dir *d)
{
    uno_dir **pp;
    if (!d) return;
    for (pp = &g_dirs; *pp; pp = &(*pp)->next) if (*pp == d) { *pp = d->next; break; }
    d->ops->closedir(d->d);
    free(d);
}

/* every handle and directory opened by code in [lo, hi): the shell calls this
 * for a failed module, the loader for an unloaded one. Returns how many. */
int uno_fs_close_range(const void *lo, const void *hi)
{
    const char *l = (const char *)lo, *h = (const char *)hi;
    int n = 0, again = 1;
    while (again) {
        uno_file *f; uno_dir *d;
        again = 0;
        for (f = g_files; f; f = f->next)
            if ((const char *)f->owner >= l && (const char *)f->owner < h) { uno_fs_close(f); n++; again = 1; break; }
        if (again) continue;
        for (d = g_dirs; d; d = d->next)
            if ((const char *)d->owner >= l && (const char *)d->owner < h) { uno_fs_closedir(d); n++; again = 1; break; }
    }
    return n;
}

/* ---- the path-based calls for the newer kinds, over their handles ----------------- */
static int gen_kind(int vol)
{
    return vol >= 0 && vol < g_nmap &&
           (g_map[vol].kind == KIND_EXFAT || g_map[vol].kind == KIND_NTFS);
}
static long gen_read_at(int vol, const char *name, long off, unsigned char *buf, long max)
{
    int idx; const uno_fsops *o = vol_ops(vol, &idx);
    void *h; long r;
    if (!o || off < 0 || !(h = o->open(idx, name, UNO_O_READ))) return -1;
    r = o->pread(h, (unsigned long long)off, buf, max);
    o->close(h);
    return r;
}
static long gen_size(int vol, const char *name)
{
    int idx; const uno_fsops *o = vol_ops(vol, &idx);
    void *h; long long n;
    if (!o || !(h = o->open(idx, name, UNO_O_READ))) return -1;
    n = o->fsize(h);
    o->close(h);
    return n > 0x7FFFFFFFll ? 0x7FFFFFFF : (long)n;   /* this API's long stops at 2 GiB */
}
static int gen_write(int vol, const char *name, const unsigned char *buf, long len)
{
    int idx, ok; const uno_fsops *o = vol_ops(vol, &idx);
    void *h;
    if (!o || len < 0 || !(h = o->open(idx, name, UNO_O_RDWR | UNO_O_CREATE | UNO_O_TRUNC))) return 0;
    ok = o->pwrite(h, 0, buf, len) == len;
    o->close(h);
    return ok;
}
static int gen_list(int vol, const char *dir, char *names, int stride, int maxn, int files_only)
{
    int idx, n = 0; const uno_fsops *o = vol_ops(vol, &idx);
    void *d; uno_dirent e;
    if (!o || !(d = o->opendir(idx, dir ? dir : ""))) return 0;
    while (o->readdir(d, &e)) {
        if (files_only && e.is_dir) continue;
        if (n < maxn) put_name(names + (long)n * stride, stride, e.name, 255);
        n++;
    }
    o->closedir(d);
    return n;
}
static int gen_isdir(int vol, const char *path)
{
    int idx; const uno_fsops *o = vol_ops(vol, &idx);
    void *d;
    if (!o || !(d = o->opendir(idx, path))) return 0;
    o->closedir(d);
    return 1;
}
