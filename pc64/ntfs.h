/* ntfs.h - the native NTFS driver, read-only (ntfs.c).
 *
 * For opening files off a disk Windows wrote: large files included, since
 * NTFS has no 4 GiB limit. Read-only by design (docs/MAMMOTH-PORT-PLAN.md 4.3):
 * a save goes to another volume. Always built.
 *
 * Handles: MFT records and their fixups, run lists (fragmented and sparse
 * files), attribute lists (a file whose attributes overflow one record),
 * resident data, directory indexes (the root and every index block the
 * index's bitmap marks in use), long names. Refuses: compressed and encrypted
 * files (the open fails), reparse points are read as plain files. */
#ifndef NTFS_H
#define NTFS_H
#include "fat.h"        /* uno_fat_dirent */

void uno_ntfs_init(void);
void uno_ntfs_remount(void);
int  uno_ntfs_volumes(void);
const char  *uno_ntfs_label(int vol);
unsigned int uno_ntfs_serial(int vol);

typedef struct uno_ntfs_file uno_ntfs_file;
uno_ntfs_file *uno_ntfs_open(int vol, const char *path);
void      uno_ntfs_close(uno_ntfs_file *f);
long long uno_ntfs_fsize(uno_ntfs_file *f);
long      uno_ntfs_pread(uno_ntfs_file *f, unsigned long long off, void *buf, long n);

typedef struct uno_ntfs_dir uno_ntfs_dir;
uno_ntfs_dir *uno_ntfs_opendir(int vol, const char *path);
int           uno_ntfs_readdir(uno_ntfs_dir *d, uno_fat_dirent *out);
void          uno_ntfs_closedir(uno_ntfs_dir *d);

#endif
