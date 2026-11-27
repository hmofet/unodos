/* partwalk.h - visit every partition on a block device (partwalk.c).
 * fn(dev, first_lba, sectors, ctx) returns 1 if it took the partition. */
#ifndef PARTWALK_H
#define PARTWALK_H
struct uno_bdev;
typedef int (*uno_part_fn)(struct uno_bdev *dev, unsigned long long first,
                           unsigned long long sectors, void *ctx);
int uno_part_walk(struct uno_bdev *dev, uno_part_fn fn, void *ctx);   /* partitions taken */
#endif
