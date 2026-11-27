#!/bin/sh
# ntfs_host_test.sh - the read-only NTFS driver against a real NTFS image.
#
#   sh tools/ntfs_host_test.sh        (from pc64/; needs gcc, mkntfs and
#                                      ntfs-3g, and sudo to mount the image)
#
# mkntfs makes the image and ntfs-3g fills it the way Windows would leave a
# disk: a resident tiny file, non-ASCII long names, a fragmented file, a sparse
# 5 GiB file, and a folder of 400 entries (so its index needs blocks).
set -e
cd "$(dirname "$0")/.."
HOSTCC="${HOSTCC:-gcc}"
command -v mkntfs >/dev/null 2>&1 && command -v ntfs-3g >/dev/null 2>&1 || { echo "ntfs_host_test: needs mkntfs and ntfs-3g"; exit 1; }
if ! sudo -n true 2>/dev/null; then echo "ntfs_host_test: SKIP (needs sudo to mount)"; exit 0; fi
B=build/ntfshost
mkdir -p "$B/mnt"
"$HOSTCC" -O1 -g -Wall -Wextra -D_FILE_OFFSET_BITS=64 -I. -o "$B/ntfs_host_test" \
    tools/ntfs_host_test.c ntfs.c partwalk.c
IMG="$B/test.img"
rm -f "$IMG"; truncate -s 256M "$IMG"
mkntfs -F -Q -q -L NTTEST "$IMG" >/dev/null 2>&1
sudo ntfs-3g -o uid=$(id -u),gid=$(id -g) "$IMG" "$B/mnt"
M="$B/mnt"
printf 'tiny!\n' > "$M/tiny.txt"
mkdir "$M/Docs Folder"
printf 'accent names\n' > "$M/Docs Folder/Café Résumé.txt"
for c in a b c; do
    head -c 262144 /dev/zero | tr '\0' "$c" >> "$M/frag.bin"
    head -c 262144 /dev/zero > "$M/spacer_$c.bin"
done
truncate -s 5368709120 "$M/sparse big.bin"
printf 'ending' >> "$M/sparse big.bin"
# 800 pieces interleaved with another file: 800 runs, more than one MFT
# record holds, so the file gets an $ATTRIBUTE_LIST and extension records
python3 - "$M" <<'PY'
import sys, os
m = sys.argv[1]
with open(os.path.join(m, "frag800.bin"), "ab") as a, open(os.path.join(m, "spacer800.bin"), "ab") as s:
    for i in range(800):
        a.write(bytes([i & 0xFF]) * 4096); a.flush(); os.fsync(a.fileno())
        s.write(b"z" * 4096); s.flush(); os.fsync(s.fileno())
PY
mkdir "$M/Many"
i=0
while [ $i -lt 400 ]; do
    n=$(printf '%04d' $i)
    printf '%s' "$n" > "$M/Many/file number $n with a long name.txt"
    i=$((i + 1))
done
sudo umount "$M"
"$B/ntfs_host_test" "$IMG"
rc=$?
rm -f "$IMG"
[ $rc = 0 ] && echo "ntfs_host_test: all passed" && exit 0
echo "ntfs_host_test: FAILED"; exit 1
