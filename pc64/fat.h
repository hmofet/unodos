/* fat.h - native FAT16/32 read+write over the block layer (see fat.c).
 *
 * Mounts every FAT16/32 partition found on every uno_blk device (GPT, MBR, or
 * superfloppy) - firmware plays no part beyond (optionally) moving sectors for
 * the fallback backend.  8.3 names; backslash-separated subdir paths
 * ("EFI\UNODOS\SANS.TTF").  This is what lets UnoDOS live on a plain FAT32
 * partition on any disk instead of "the ESP the firmware happened to expose".
 */
#ifndef PC64_FAT_H
#define PC64_FAT_H

/* Scan all block devices + mount FAT volumes.  Idempotent. */
void uno_fat_init(void);

/* M3 detach support: flush dirty cache lines (while the old transport is
 * still alive); re-scan volumes over the current device set (after the
 * transport changed - drops the cache unflushed); detach-eligibility gate
 * (a FAT volume lives on the disk the native AHCI driver will reach). */
void uno_fat_sync(void);
void uno_fat_remount(void);
int  uno_fat_native_eligible(void);
/* The same question with its working shown: which volume carries the system,
 * which native storage controllers PCI can see, and whether one of them is the
 * one the system is actually on.  PCI config reads only - nothing is mapped
 * and no controller register is touched, so it is safe while the firmware
 * still owns them.  Writes at most `cap`-1 bytes plus a NUL; returns the
 * length.  Read this BEFORE detaching a machine you have just installed to. */
int  uno_fat_native_status(char *buf, int cap);

int         uno_fat_volumes(void);
const char *uno_fat_label(int vol);              /* 11-char volume label / ""  */
unsigned int uno_fat_serial(int vol);            /* BPB volume id (dedup key)  */
struct uno_bdev *uno_fat_dev(int vol);           /* backing block device / 0   */

/* root or subdir listing: begin() returns file count + snapshots names,
 * get() copies entry i.  dir "" or NULL = root; else a backslash path. */
int  uno_fat_list(int vol, const char *dir, char (*names)[13], int maxn);

/* like uno_fat_list, but with metadata (dir flag + byte size) and INCLUDING
 * subdirectory entries; "."/"..", labels, LFN and deleted entries are skipped.
 * Fills up to maxn entries; returns the total count (may exceed maxn). */
typedef struct { char name[13]; int is_dir; long size; } uno_fat_entry;
int  uno_fat_list_ex(int vol, const char *dir, uno_fat_entry *ents, int maxn);

/* 1 if `path` names a directory on this volume ("" / NULL = the root, which
 * always is).  A plain file and a missing name both answer 0 - do NOT infer
 * this from uno_fat_list_ex's count, which cannot tell a file from an empty
 * directory. */
int  uno_fat_isdir(int vol, const char *path);

/* read a file by path; returns bytes read (<= max), or -1 if not found */
long uno_fat_read(int vol, const char *path, unsigned char *buf, long max);

/* a file's size in bytes, or -1 if not found */
long uno_fat_size(int vol, const char *path);

/* drop the sequential-read cursor (see fat.c) - called automatically by the
 * write/delete/rename/remount paths; exposed for anything that moves sectors
 * behind this driver's back. */
void uno_fat_seq_flush(void);

/* read from byte `off` - what the audio decoders stream large media through,
 * so a file never has to fit in RAM.  Returns bytes read (0 at/past EOF), or
 * -1 if not found. */
long uno_fat_read_at(int vol, const char *path, long off,
                     unsigned char *buf, long max);

/* create/overwrite a file with exactly len bytes; makes no directories.
 * returns 1 on success. */
int  uno_fat_write(int vol, const char *path, const unsigned char *buf, long len);

/* delete a file; returns 1 if it existed and was removed. */
int  uno_fat_delete(int vol, const char *path);

/* create ONE directory level ("DOCS" or "EFI\DOCS"; the parent must already
 * exist).  Returns 1 on success, 0 on failure - an existing entry of that
 * name counts as failure (harmless: nothing is touched). */
int  uno_fat_mkdir(int vol, const char *path);

/* rename a file or subdirectory within its directory (newname is a bare 8.3
 * name, no path).  Returns 1 on success, 0 if the source is missing or the
 * new name is already taken there. */
int  uno_fat_rename(int vol, const char *path, const char *newname);

/* ---- files by handle (2026-11-27; the Mammoth port plan, 4.1 and 4.2) -----
 * Positional reads and writes with 64-bit offsets, truncate, a size that
 * changes, and a replace that works while the old file is still open: its
 * handle goes on reading the old bytes until it closes. Every handle on one
 * file shares that file's state, so two handles always agree. Paths may use
 * long names (a component matches a file's long name, case folded, or its
 * 8.3 name). A new file gets its name as given: a long name is written as a
 * long-name entry run with a generated NAME~N.EXT alias.
 * FAT32 caps a file at 4 GiB - 1 byte; a write past that fails.
 *
 * A read or write from a task yields between clusters and fails (-1) only if
 * that file was truncated or the volume remounted while it was away. A
 * remount makes every open handle fail; close it and open again. */
#define UNO_FO_READ   0
#define UNO_FO_RDWR   1
#define UNO_FO_CREATE 2          /* with RDWR: create if missing              */
#define UNO_FO_TRUNC  4          /* with RDWR: empty it                        */
#define UNO_FO_TEMP   8          /* delete when the last handle closes         */
typedef struct uno_fat_file uno_fat_file;
uno_fat_file *uno_fat_open(int vol, const char *path, int mode);
void      uno_fat_close(uno_fat_file *f);
long long uno_fat_fsize(uno_fat_file *f);
/* bytes moved, 0 at end of file (read), -1 on error */
long      uno_fat_pread(uno_fat_file *f, unsigned long long off, void *buf, long n);
long      uno_fat_pwrite(uno_fat_file *f, unsigned long long off, const void *buf, long n);
int       uno_fat_ftruncate(uno_fat_file *f, unsigned long long size);  /* 1 = ok */
int       uno_fat_fsync(uno_fat_file *f);              /* size + chain to disk */
/* `from` takes `to`'s place (to's entry and long name are kept); 1 = ok */
int       uno_fat_replace(int vol, const char *from, const char *to);
int       uno_fat_remove(int vol, const char *path);    /* a file; 1 = ok      */
long long uno_fat_free_bytes(int vol);                  /* first call scans    */

/* directory iteration with long names (UTF-8), sizes and times */
typedef struct {
    char               name[256];
    unsigned long long size;
    unsigned char      is_dir;
    unsigned int       mtime;        /* seconds since 1970, 0 = unknown        */
} uno_fat_dirent;
typedef struct uno_fat_dir uno_fat_dir;
uno_fat_dir *uno_fat_opendir(int vol, const char *path);   /* "" = the root    */
int          uno_fat_readdir(uno_fat_dir *d, uno_fat_dirent *out);  /* 1 = entry */
void         uno_fat_closedir(uno_fat_dir *d);

/* Boot-time storage self-test (inert unless armed): on any writable FAT volume
 * holding "WRTEST.REQ", read it, write "WRTEST.OK" containing that text plus a
 * native-FAT-rw tag, then delete the request.  Proves read+write+delete over
 * whatever sector transport is active, on a deterministic target, with zero
 * effect on a normal system (no request file -> no-op).  Returns volumes hit. */
int  uno_fat_selftest(void);

/* Format [first_lba, first_lba+sectors) on a raw block device as FAT32 (the
 * mount-compatible layout of flash/UnoDisk.cs).  Writes RAW via dev->write, so
 * the caller must uno_fat_remount() afterwards to surface the new volume.  1 on
 * success, 0 on failure (read-only device / geometry too small for FAT32).
 * The disk-authoring framework unostorage_prepare_esp() calls this. */
struct uno_bdev;
int  uno_fat_mkfs(struct uno_bdev *dev, unsigned long long first_lba,
                  unsigned long long sectors, const char *label);

#endif
