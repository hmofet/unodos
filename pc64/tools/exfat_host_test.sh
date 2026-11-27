#!/bin/sh
# exfat_host_test.sh - the exFAT driver against real exFAT images.
#
#   sh tools/exfat_host_test.sh        (from pc64/; needs gcc, exfatprogs, and
#                                       sudo for a loop mount of the image)
#
# mkfs.exfat makes the image; the Linux kernel's own exFAT driver (a loop
# mount) seeds it - long names, a folder, a deliberately fragmented file - and
# reads back afterwards what this driver wrote; fsck.exfat grades the volume.
# The big phase writes past 4 GiB on a sparse image.
set -e
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-gcc}"
for t in mkfs.exfat fsck.exfat; do
    command -v "$t" >/dev/null 2>&1 || { echo "exfat_host_test: needs $t (exfatprogs)"; exit 1; }
done
if ! sudo -n true 2>/dev/null; then echo "exfat_host_test: SKIP (needs sudo for a loop mount)"; exit 0; fi
B=build/exfathost
mkdir -p "$B"
"$HOSTCC" -O1 -g -Wall -Wextra -D_FILE_OFFSET_BITS=64 -I. -o "$B/exfat_host_test" \
    tools/exfat_host_test.c exfat.c partwalk.c
MNT="$B/mnt"
mkdir -p "$MNT"
# the reference reader/writer: the kernel's exFAT driver when it is there,
# else exfat-fuse (another independent implementation)
if sudo modprobe exfat 2>/dev/null; then
    xmount() { sudo mount -o loop,uid=$(id -u)"$3" "$1" "$2"; }
else
    command -v mount.exfat-fuse >/dev/null 2>&1 || { echo "exfat_host_test: needs the exfat module or exfat-fuse"; exit 1; }
    xmount() { XLOOP=$(sudo losetup -f --show "$1"); sudo mount.exfat-fuse -o uid=$(id -u),gid=$(id -g)"$3" "$XLOOP" "$2" >/dev/null; }
fi
XLOOP=""
xumount() { sudo umount "$1"; [ -n "$XLOOP" ] && sudo losetup -d "$XLOOP"; XLOOP=""; }
fail=0

IMG="$B/main.img"
rm -f "$IMG"; truncate -s 256M "$IMG"
mkfs.exfat -c 32K -L EXTEST "$IMG" >/dev/null
xmount "$IMG" "$MNT" ""
mkdir "$MNT/Seeded Folder"
printf 'hello exfat\n' > "$MNT/Seeded Folder/hello world.txt"
head -c 65536 /dev/zero | tr '\0' a > "$MNT/frag.bin"
head -c 65536 /dev/zero > "$MNT/spacer.bin"
head -c 65536 /dev/zero | tr '\0' b >> "$MNT/frag.bin"
head -c 65536 /dev/zero > "$MNT/spacer2.bin"
head -c 65536 /dev/zero | tr '\0' c >> "$MNT/frag.bin"
xumount "$MNT"
"$B/exfat_host_test" "$IMG" main || fail=1
if fsck.exfat -n "$IMG" > "$B/fsck.txt" 2>&1; then echo "EX-30     PASS  fsck.exfat finds the volume clean"
else cat "$B/fsck.txt"; echo "EX-30     FAIL  fsck.exfat"; fail=1; fi
xmount "$IMG" "$MNT" ",ro"
got=$(cat "$MNT/target.txt" 2>/dev/null)
inside=$(cat "$MNT/New Folder/inside.txt" 2>/dev/null)
many=$(ls "$MNT/New Folder" 2>/dev/null | wc -l)
long=$(head -c 1 "$MNT/Seeded Folder/a brand new file with a long name.dat" 2>/dev/null | wc -c)
grow=$(stat -c %s "$MNT/grow.bin" 2>/dev/null)
xumount "$MNT"
if [ "$got" = "new contents" ] && [ "$inside" = "inside" ] && [ "$many" = 301 ] && [ "$long" = 1 ] && [ "$grow" = 570000 ]; then
    echo "EX-31     PASS  an independent exFAT driver reads what this one wrote"
else
    echo "EX-31     FAIL  linux read '$got' '$inside' $many $long $grow"; fail=1
fi

IMG="$B/big.img"
rm -f "$IMG"; truncate -s 6G "$IMG"
mkfs.exfat -c 128K -L EXBIG "$IMG" >/dev/null
"$B/exfat_host_test" "$IMG" big || fail=1
if fsck.exfat -n "$IMG" > "$B/fsck_big.txt" 2>&1; then echo "EX-32     PASS  fsck.exfat finds the big volume clean"
else cat "$B/fsck_big.txt"; echo "EX-32     FAIL  fsck.exfat (big)"; fail=1; fi
xmount "$IMG" "$MNT" ",ro"
sz=$(stat -c %s "$MNT/huge file.bin" 2>/dev/null)
xumount "$MNT"
if [ "$sz" = $((0x120000000 + 65536)) ]; then echo "EX-33     PASS  Linux sees the 4.5 GiB file at its size"
else echo "EX-33     FAIL  Linux sees '$sz'"; fail=1; fi
rm -f "$B/big.img"

[ $fail = 0 ] && echo "exfat_host_test: all passed" && exit 0
echo "exfat_host_test: FAILED"; exit 1
