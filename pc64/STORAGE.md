# UnoDOS/pc64 native storage

pc64 owns its filesystem. Partition scanning and FAT16/32 read+write are done by
UnoDOS code over its own block layer; the UEFI firmware no longer parses the
filesystem, while attached it only moves sectors, and once the OS detaches
(a later milestone) even that becomes native. The practical result: **UnoDOS
runs from any FAT32 partition on any disk, not just the ESP the firmware
happened to expose.**

## Layers

```
 apps / shell            uno_fs_read / uno_fs_write / uno_fs_list  (pc64_fs.c)
        │
 fat.c                   native FAT16/32: dir walk, cluster chains, R/W/create/
        │                delete; GPT + MBR + superfloppy partition discovery;
        │                mounts EVERY FAT16/32 partition (ESP or basic-data)
        │
 blkdev.c                512 B/sector block-device registry
    ┌───┴───────────────────────────────────────────────┐
 ahci.c (native)                    EFI Block IO backend (blkdev.c)
 PCI 01/06, polled DMA,             wraps firmware whole-disk handles;
 no firmware, no IRQ                the sector transport while attached
    └── used when DETACHED ──┘      └── used while ATTACHED ──┘
```

`pc64_fs.c` presents one ordered volume list: RAM disk (0) → native FAT mounts →
any remaining firmware Simple-File-System volumes (e.g. the boot USB behind
xHCI, which has no native block driver), de-duplicated by FAT serial. The RAM
disk and native FAT volumes are writable (`uno_fs_write`); firmware SFS is
read-only here.

## One driver per controller (why the native drivers are gated)

While UEFI boot services are live, the **firmware** owns the AHCI/NVMe
controllers. If a native driver reprograms one (stops a port, repoints the
command list/queues to its own buffers, restarts), it breaks the firmware's own
Block IO, which corrupted an installer disk clone mid-write. So:

- **Attached** (boot services live): `blkdev` uses the **EFI Block IO backend**
  for every disk. Our FAT code still does all partition + filesystem work; only
  the sector transport is firmware.
- **Detached** (after `ExitBootServices`: M3, SHIPPED): the native drivers
  (`ahci.c` for SATA, `nvme.c` for PCIe SSDs, `sdhci.c` for eMMC/SD) are the
  only things on the bus and firmware Block IO is gone.

The gate is `uno_pc64_detached()` (in `uefi_main.c`).  The detach itself is
automatic at the end of boot when the native stack covers the machine: linear
framebuffer + a native keyboard + a calibrated TSC + **a UnoDOS system volume
on a controller a native driver binds, AHCI (01/06), NVMe (01/08) or SDHCI
(08/05)**
(`uno_fat_native_eligible()`: a foreign FAT partition alone must not count,
or a USB-booted system would detach away its own boot volume and the
firmware-dependent Install app).  The sequence is `uno_fat_sync()` (flush the
write-back cache over the dying transport) → `GetMemoryMap`+`ExitBootServices`
→ `uno_blk_detach()` (drop fw devices, `uno_ahci_init()` + `uno_nvme_init()`
+ `uno_sdhci_init()`) → `uno_fat_remount()` → `uno_fs_remap()`.  Build with
`-DUNO_NO_DETACH` to keep a build permanently attached.

`nvme.c` is the same polled/bounded shape as `ahci.c`: admin + one I/O queue
pair in static 4 KB-aligned buffers, PRP1/PRP2 (+ a static PRP list page for
64 KB chunks), completion by phase-bit poll, every 512-byte-LBA namespace
registered as `nvme0..`. Namespaces formatted with 4 KB LBAs are skipped
(fat.c speaks 512-byte sectors). Verify with `python3 tools/nvme_test.py`:
boots the packed GPT image as an **NVMe-only** machine, asserts the detach,
opens a `.UNO` off the NVMe ESP (read path), saves in the Editor and pulls
`NOTES.TXT` back out of the raw image with mtools (write path).

`sdhci.c` (the Surface Laptop Go's eMMC is the target; SD cards come along
for free) does the standard dual identity probe, SD (CMD8 + ACMD41) first,
then eMMC/MMC (CMD1, host-assigned RCA, EXT_CSD capacity for > 2 GB), and a
shared data plane: 4-bit bus at 25 MHz, single-block CMD17/CMD24 with PIO
through the buffer-data port (no DMA descriptors; multi-block/SDMA is the
upgrade if it ever matters). Byte- and block-addressed cards both handled.
Verify: `python3 tools/sdhci_test.py` (WSL, SD path, build with
`UNO_EXTRA='-DUNO_SDHCI_TEST -DUNO_DBGCON'`) and `python tools\emmc_test_win.py`
(Windows QEMU ≥ 9.1, whose `-device emmc` models the MMC handshake; WSL's
QEMU 8.2 has SD only). Both boot from a USB stick with the image on the
card, so the card is the ONLY gate-eligible volume: they prove the 08/05
gate line, detach-time re-registration, post-detach `.UNO` loads, and a
raw-verified Editor save. `-DUNO_SDHCI_TEST` exists because OVMF ships no
SdMmc driver (the card is firmware-invisible in QEMU, so the eager attached
bring-up stands in for the firmware eMMC volume a real machine provides -
and is safe there for the same reason: nobody else drives the controller).

**The dirty-line lesson (found by the NVMe test):** `uno_fat_write`'s create path
once wrote the new 8.3 name into a cache line *without* marking it dirty;
`fat_alloc`'s free-scan then churned the 8-line cache, evicting the clean line
and silently discarding the name, the final entry-fill stamped cluster/size
into a slot whose name was zeroed, i.e. an invisible file + leaked chain, on
every post-detach save on ANY native transport. If you touch a cache line's
bytes, `cache_put()` it in the same breath.

## Sector-buffer alignment (a footgun)

EFI Block IO honours `Media->IoAlign`, and native AHCI DMAs straight out of the
buffer. An **unaligned** sector buffer silently returns `0xFF`-filled garbage
(not an error) on some controllers/firmware. `fat.c`'s sector cache therefore
aligns its line buffers (`uint8_t buf[512] __attribute__((aligned(128)))`).
Symptom if you ever regress it: a raw `bdev->read(lba)` returns correct data but
the cached read of the same LBA returns `0xFF`: mount succeeds (label comes
from the BPB via a stack buffer) but every file read fails.

## Files by handle (2026-11-27)

`pc64_fs.h` "files by handle" and `fat.h` "Files by handle": open a file once,
then read and write at any 64-bit offset, change its size, sync, and close.
Added for the Mammoth port (`docs/MAMMOTH-PORT-PLAN.md` 4.1, 4.2) and for
anything that streams. How it is built, in `fat.c`:

- **One node per open file.** Every handle on a file shares its size, first
  cluster and cluster map, so two handles always agree. A file is identified by
  its directory entry's position, which FAT never moves.
- **The cluster map.** A node records every 64th cluster of the chain as it is
  walked, and where the last access ended. A seek near the end of a 4 GiB file
  is an array index and at most 63 FAT hops, not a walk from the first cluster.
- **Replace and remove while open.** `uno_fs_replace(from, to)` points `to`'s
  entry (its long name included) at `from`'s chain and orphans any node still
  open on the old `to`: that handle keeps reading the old bytes, and the old
  chain is freed at its last close. Remove does the same; so does the old
  whole-file `uno_fs_write` over a file somebody has open (it used to free the
  chain under the reader). A crash in that window leaks clusters, nothing else.
- **Sizes on disk** are written at `fsync` and `close`. A crash mid-write
  leaves the old length.
- **Long names are read** in path lookup and in `uno_fs_readdir`. A new file
  still needs an 8.3 name (long-name writing is plan step 5); a long name that
  does not fit is refused, never truncated.
- **Free space** is counted once per mount, then kept current, and written to
  the FAT32 FSInfo sector, which this driver had never updated before.
- **From a task**, a handle read or write yields between clusters and fails
  only if that file was truncated or the volume remounted meanwhile. The
  path-based `uno_fs_read_at` still gives up on any write to the volume
  (S-TSK-09).
- **Other volume kinds** answer through a per-volume operations table in
  `pc64_fs.c`: the RAM disk does read/write handles but no replace, remove or
  TEMP (it has no delete); firmware volumes are read-only.

Limits: FAT32 caps a file at 4 GiB - 1 byte (exFAT is plan step 5); 512-byte
sectors only, as before.

## exFAT and NTFS (2026-11-27)

Two more native filesystems behind the same handle API (`pc64_fs.c` gives
each an operations table; `uno_fs_kind` reports 3 and 4), found on any disk by
`partwalk.c` (GPT, MBR, or a whole-disk volume):

- **exFAT, read and write** (`exfat.c`, `exfat.h`), for files of 4 GiB and
  more and for the large sticks that come formatted with it. Long names (the
  only kind exFAT has), the allocation bitmap, the up-case table and name
  hashes, contiguous (NoFatChain) files kept contiguous while the next
  cluster is free and converted to a FAT chain when it is not, folders that
  grow, and the same open-file rules as FAT (replace and remove while open,
  per-file task reads). **Built only with `UNO_EXFAT` (default on)**; the
  published images are built `UNO_EXFAT=0`, and `tools/mkrelease.sh` refuses a
  kernel carrying the driver's marker. Why: `docs/MAMMOTH-PORT-PLAN.md` 4.3.
  Not done: TexFAT (a second FAT) and the volume-dirty flag.
- **NTFS, read-only** (`ntfs.c`, `ntfs.h`), always built: MFT records with
  their fixups, run lists (fragmented and sparse files), attribute lists,
  resident data, directory indexes with their blocks and bitmap, long names.
  Compressed and encrypted files do not open. A save goes to another volume.

## Verifying (headless)

- `sh tools/fat_host_test.sh`: the handle layer on the host against real
  FAT32 images made by `mkfs.vfat` (seeded with long names by mtools), graded
  by `fsck.vfat` and by reading the results back with mtools; past 2 GiB on a
  sparse 4.5 GiB image. In the merge gate.
- `sh tools/exfat_host_test.sh` and `sh tools/ntfs_host_test.sh`: images from
  `mkfs.exfat` and `mkntfs`, seeded and read back through other
  implementations (the kernel's or FUSE's exFAT, ntfs-3g), `fsck.exfat`; a
  file at 4.5 GiB on exFAT, a sparse 5 GiB file and an 800-fragment file on
  NTFS. Both in the merge gate (they skip without sudo for the loop mount).
- SPECTEST `S-FH` (storage area): the same calls on the booted machine's
  disk, from tasks, and the heap's growth (`UNO_SPEC_MEM=2048` to see it in
  QEMU).

`python3 tools/storage_test.py` (WSL/Linux; `UNO_KVM=1` to use KVM,
`UNO_PREBUILT=1` to run an already-built self-test image without rebuilding)
boots the USB image plus a plain FAT32 **basic-data** (type 0700, *not* an ESP)
disk on the q35 AHCI controller. It confirms:

- **read**: a `MARKER.TXT` placed offline survives and is readable;
- **write + delete**: a gated boot-time self-test (`uno_fat_selftest()`, built
  only with `-DUNO_STORTEST`, inert unless a `WRTEST.REQ` file is present) turns
  `WRTEST.REQ` into `WRTEST.OK` and removes the request; mtools confirms offline.

The test rebuilds a clean production image (no self-test flag) afterward. Build
`-DUNO_DBGCON` to mirror `dbg_puts` to the QEMU debugcon log for driver
debugging.

## Files

| File | Role |
|---|---|
| `blkdev.{c,h}` | block-device registry + firmware-Block-IO backend + native gate |
| `ahci.c` | native AHCI (SATA) driver (detached-mode transport) |
| `nvme.c` | native NVMe driver (detached-mode transport) |
| `sdhci.c` | native SDHCI driver: eMMC + SD (detached-mode transport) |
| `fat.{c,h}` | native FAT16/32 R/W + partition discovery + `uno_fat_selftest` |
| `pc64_fs.{c,h}` | unified volume list + `uno_fs_read/write/writable` |
| `tools/storage_test.py` | headless QEMU/KVM read+write+delete verification |
| `tools/nvme_test.py` | NVMe-only boot: detach + `.UNO` read + raw-verified write |
| `tools/sdhci_test.py` | USB boot + SD card: 08/05 gate, detach, raw-verified write |
| `tools/emmc_test_win.py` | same via Windows QEMU ≥ 9.1's `-device emmc` (MMC handshake) |
