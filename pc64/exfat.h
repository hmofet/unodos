/* exfat.h - the native exFAT driver (exfat.c): files of any size.
 *
 * FAT32 stops at 4 GiB - 1 byte per file; exFAT does not, and it is what large
 * removable disks come formatted with. Same handle interface as fat.h's "Files
 * by handle" (the same UNO_FO_* modes and uno_fat_dirent), so pc64_fs.c serves
 * it through one more operations table.
 *
 * BUILT ONLY WITH UNO_EXFAT (pc64/build.sh, on by default): Microsoft
 * published the specification in 2019, and whether its patent statement
 * covers an independent OS is not settled here, so a published image can be
 * built without the driver (UNO_EXFAT=0) and tools/mkrelease.sh checks. See
 * docs/MAMMOTH-PORT-PLAN.md 4.3.
 *
 * Read and write: create (long names, the only kind exFAT has), positional
 * write, truncate, replace while open (the old handle keeps its bytes),
 * remove, mkdir, the allocation bitmap, contiguous (no-FAT-chain) files kept
 * contiguous while they can be and converted to a chain when they cannot.
 * Not done: TexFAT (the second FAT), and the volume-dirty flag. */
#ifndef EXFAT_H
#define EXFAT_H
#include "fat.h"        /* UNO_FO_*, uno_fat_dirent */

void uno_exfat_init(void);
void uno_exfat_remount(void);
int  uno_exfat_volumes(void);
const char  *uno_exfat_label(int vol);
unsigned int uno_exfat_serial(int vol);
int  uno_exfat_writable(int vol);

typedef struct uno_exfat_file uno_exfat_file;
uno_exfat_file *uno_exfat_open(int vol, const char *path, int mode);
void      uno_exfat_close(uno_exfat_file *f);
long long uno_exfat_fsize(uno_exfat_file *f);
long      uno_exfat_pread(uno_exfat_file *f, unsigned long long off, void *buf, long n);
long      uno_exfat_pwrite(uno_exfat_file *f, unsigned long long off, const void *buf, long n);
int       uno_exfat_ftruncate(uno_exfat_file *f, unsigned long long size);
int       uno_exfat_fsync(uno_exfat_file *f);
int       uno_exfat_replace(int vol, const char *from, const char *to);
int       uno_exfat_remove(int vol, const char *path);
int       uno_exfat_mkdir(int vol, const char *path);
long long uno_exfat_free_bytes(int vol);

typedef struct uno_exfat_dir uno_exfat_dir;
uno_exfat_dir *uno_exfat_opendir(int vol, const char *path);
int            uno_exfat_readdir(uno_exfat_dir *d, uno_fat_dirent *out);
void           uno_exfat_closedir(uno_exfat_dir *d);

#endif
