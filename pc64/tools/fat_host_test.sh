#!/bin/sh
# fat_host_test.sh - the FAT driver's file handles against real FAT32 images.
#
#   sh tools/fat_host_test.sh          (from pc64/; needs gcc, mkfs.vfat,
#                                       fsck.vfat and mtools)
#
# Builds fat.c natively with tools/fat_host_test.c, runs the contracts on a
# freshly made image, then grades the image with tools that are not ours:
# fsck.vfat must find nothing to fix, and mtools must read back what the
# handles wrote (including through a long name the driver did not create).
# The "big" phase writes past 2 GiB on a sparse 4.5 GiB image.
set -e
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-gcc}"
for t in mkfs.vfat fsck.vfat mcopy mtype; do
    command -v "$t" >/dev/null 2>&1 || { echo "fat_host_test: needs $t (dosfstools, mtools)"; exit 1; }
done
B=build/fathost
mkdir -p "$B"
"$HOSTCC" -O1 -g -Wall -Wextra -D_FILE_OFFSET_BITS=64 -I. -o "$B/fat_host_test" \
    tools/fat_host_test.c fat.c
fail=0

# ---- main: a 300 MB FAT32 with 4 KB clusters, seeded by mtools ------------
IMG="$B/main.img"
rm -f "$IMG"
truncate -s 300M "$IMG"
mkfs.vfat -F 32 -s 8 -n FHTEST "$IMG" >/dev/null
printf 'long-named file body\r\n' > "$B/body.txt"
MTOOLS_SKIP_CHECK=1 mmd -i "$IMG" "::/Long Folder Name"
MTOOLS_SKIP_CHECK=1 mcopy -i "$IMG" "$B/body.txt" "::/Long Folder Name/access.log.2026-11-27"
"$B/fat_host_test" "$IMG" main || fail=1
if ! fsck.vfat -n "$IMG" > "$B/fsck_main.txt" 2>&1; then
    cat "$B/fsck_main.txt"; echo "FH-30     FAIL  fsck.vfat found damage"; fail=1
else
    echo "FH-30     PASS  fsck.vfat finds the image clean"
fi
got=$(MTOOLS_SKIP_CHECK=1 mtype -i "$IMG" "::/Long Folder Name/access.log.2026-11-27")
if [ "$got" = "replaced through a handle" ]; then
    echo "FH-31     PASS  mtools reads the replaced file under its long name"
else
    echo "FH-31     FAIL  mtools read '$got'"; fail=1
fi
sz=$(MTOOLS_SKIP_CHECK=1 mdir -i "$IMG" -b "::/DATA.BIN" >/dev/null 2>&1 && \
     MTOOLS_SKIP_CHECK=1 mtype -i "$IMG" "::/DATA.BIN" | wc -c)
if [ "$sz" = "1000000" ]; then
    echo "FH-32     PASS  mtools sees DATA.BIN at its truncated size"
else
    echo "FH-32     FAIL  mtools sees DATA.BIN as $sz bytes"; fail=1
fi
lst=$(MTOOLS_SKIP_CHECK=1 mdir -i "$IMG" "::/" 2>/dev/null)
b1=$(MTOOLS_SKIP_CHECK=1 mtype -i "$IMG" "::/brand new long name.txt" 2>/dev/null)
b2=$(MTOOLS_SKIP_CHECK=1 mtype -i "$IMG" "::/brand new long name (2).txt" 2>/dev/null)
mv=$(MTOOLS_SKIP_CHECK=1 mtype -i "$IMG" "::/Long Folder Name/moved under a long name.log" 2>/dev/null)
if [ "$b1" = "long body" ] && [ "$b2" = "second" ] && [ "$mv" = "moved" ] && \
   echo "$lst" | grep -q "Mixed.Txt" && echo "$lst" | grep -q "^lower  *txt"; then
    echo "FH-35     PASS  mtools reads files created with long names, by those names"
else
    echo "$lst"
    echo "FH-35     FAIL  mtools: '$b1' '$b2' '$mv'"; fail=1
fi
if MTOOLS_SKIP_CHECK=1 mdir -i "$IMG" "::/NEW.TMP" >/dev/null 2>&1 || \
   MTOOLS_SKIP_CHECK=1 mdir -i "$IMG" "::/SCRATCH.TMP" >/dev/null 2>&1; then
    echo "FH-33     FAIL  a temp file survived"; fail=1
else
    echo "FH-33     PASS  no temp file left behind"
fi

# ---- big: past 2 GiB on a sparse 4.5 GiB image ------------------------------
IMG="$B/big.img"
rm -f "$IMG"
truncate -s 4608M "$IMG"
mkfs.vfat -F 32 -s 64 -n FHBIG "$IMG" >/dev/null
"$B/fat_host_test" "$IMG" big || fail=1
if ! fsck.vfat -n "$IMG" > "$B/fsck_big.txt" 2>&1; then
    cat "$B/fsck_big.txt"; echo "FH-34     FAIL  fsck.vfat found damage (big)"; fail=1
else
    echo "FH-34     PASS  fsck.vfat finds the big image clean"
fi
rm -f "$B/big.img"

[ $fail = 0 ] && echo "fat_host_test: all passed" && exit 0
echo "fat_host_test: FAILED"; exit 1
