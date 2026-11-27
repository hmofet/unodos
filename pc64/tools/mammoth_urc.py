#!/usr/bin/env python3
"""mammoth_urc - Mammoth on UnoDOS, driven like a person would, with a big file.

    MAMMOTH_SRC=/path/to/mammoth UNO_DEBUG=1 ./build.sh
    python3 tools/mammoth_urc.py [--big-mb 2200]

The plan's verification D (docs/MAMMOTH-PORT-PLAN.md section 8): a scripted open,
edit, save and byte-compare of a multi-gigabyte file pulled back out of the disk
image. Two passes in one boot:

  1. a new document: type a line, Ctrl+S, name it in the shared Save As dialog,
     Enter. The file must appear on the disk with exactly that text.
  2. BIGFILE.TXT, staged onto the disk before boot (default 2200 MB, past the
     2 GiB the old file API could address): open it through the Open dialog,
     type at the very start and at the very end, Ctrl+S. Mammoth writes a new
     copy beside it and swaps it in (UnoDOS's replace-while-open), all while
     the window stays live. The result must be exactly the original with the
     two edits, byte for byte, and the volume must pass fsck.vfat.

The image is read while the guest runs only to see when the save has landed
(the size changes and the temporary file is gone); the verdict comes after
power-off. Needs MAMMOTH.UNO in build/esp (skips otherwise), mtools, fsck.vfat.
"""
import argparse, hashlib, os, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import remote_qemu as RQ                                  # noqa: E402
from urcui import UrcUi                                   # noqa: E402

PART = 2048 * 512                                         # the ESP starts at LBA 2048
fails = []


def check(cond, what):
    print(("  ok   " if cond else "  FAIL ") + what)
    if not cond:
        fails.append(what)


def mt(*args, **k):
    env = dict(os.environ, MTOOLS_SKIP_CHECK="1")
    return subprocess.run(list(args), env=env, capture_output=True, **k)


def img():
    return "%s@@%d" % (RQ.DISK, PART)


def line(i):
    return b"line %010d the quick brown fox jumps over the lazy dog\r\n" % i


def make_big(path, mb):
    """Deterministic CRLF text of about `mb` MB; returns (size, sha256)."""
    h = hashlib.sha256()
    n = 0
    with open(path, "wb") as f:
        i = 0
        target = mb * (1 << 20)
        while n < target:
            chunk = b"".join(line(i + k) for k in range(4096))
            i += 4096
            f.write(chunk)
            h.update(chunk)
            n += len(chunk)
    return n, h.hexdigest()


def stat_size(name):
    r = mt("mdir", "-i", img(), "-b", "::/" + name)
    if r.returncode:
        return -1
    out = mt("mdir", "-i", img(), "::/" + name).stdout.decode(errors="replace")
    for ln in out.splitlines():
        parts = ln.split()
        if len(parts) >= 3 and parts[0].upper() == name.split(".")[0].upper():
            try:
                return int(parts[2].replace(",", "").replace(" ", ""))
            except ValueError:
                pass
    return -1


def temps_present():
    out = mt("mdir", "-i", img(), "-b", "::/").stdout.decode(errors="replace")
    return any("~MM" in x.upper() for x in out.splitlines())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--big-mb", type=int, default=2200)
    a = ap.parse_args()
    if not os.path.exists(os.path.join(RQ.ESP, "APPS", "MAMMOTH.UNO")):
        print("SKIP: no build/esp/APPS/MAMMOTH.UNO (build with MAMMOTH_SRC=...)")
        return 0
    os.environ.setdefault("UNO_DISK_MB", str(max(512, a.big_mb * 2 + 600)))
    os.environ.setdefault("URC_MEM_MB", "2048")
    if os.path.exists("/dev/kvm") and os.access("/dev/kvm", os.R_OK | os.W_OK):
        os.environ.setdefault("URC_KVM", "1")         # a 2 GB save under TCG takes half an hour
    big = os.path.join(os.path.dirname(RQ.DISK), "mammoth_big.txt")
    print("making %d MB of text..." % a.big_mb)
    size, digest = make_big(big, a.big_mb)
    print("  %d bytes" % size)

    # UrcUi.start() builds the disk and boots in one go; stage the big file
    # between the two by building the disk first and telling start() not to.
    RQ.build_disk()
    r = mt("mcopy", "-i", img(), "-o", big, "::/BIGFILE.TXT")
    check(r.returncode == 0, "BIGFILE.TXT staged onto the disk (%d bytes)" % size)
    real_build = RQ.build_disk
    RQ.build_disk = lambda: None
    try:
        with UrcUi() as ui:
            ui.launch_id("mammoth", settle=8.0)
            check(any(t.startswith("Mammoth") for t in ui.windows()), "Mammoth opened")
            ui.shot("mammoth_open")

            # ---- pass 1: a new file through Save As --------------------------
            ui.text("Hello from Mammoth on UnoDOS")
            ui.key(ord("s") - 96, ctrl=1, settle=2.0)        # Ctrl+S: untitled -> dialog
            ui.shot("mammoth_saveas")
            ui.text("NOTE.TXT", settle=0.1)
            ui.key(0x0D, settle=4.0)
            ui.shot("mammoth_saved")

            # ---- pass 2: the big file ----------------------------------------
            ui.key(ord("o") - 96, ctrl=1, settle=2.0)        # Ctrl+O
            ui.text("BIGFILE.TXT", settle=0.1)
            ui.key(0x0D, settle=10.0)
            ui.shot("mammoth_big_open")
            ui.key(0, scan=0x05, ctrl=1, settle=1.0)         # Ctrl+Home
            ui.text("EDITED AT THE START. ")
            ui.key(0, scan=0x06, ctrl=1, settle=3.0)         # Ctrl+End
            ui.text("EDITED AT THE END.")
            ui.shot("mammoth_big_edited")
            ui.key(ord("s") - 96, ctrl=1, settle=2.0)        # Ctrl+S: has a path, saves
            want = size + len("EDITED AT THE START. ") + len("EDITED AT THE END.")
            t0 = time.time()
            landed = False
            while time.time() - t0 < 1800:
                time.sleep(10)
                if not ui.alive():
                    break
                if stat_size("BIGFILE.TXT") == want and not temps_present():
                    landed = True
                    break
                ui.shot("mammoth_big_saving")
            print("  save took %.0f s" % (time.time() - t0))
            ui.shot("mammoth_big_saved")
            check(landed, "the save landed (BIGFILE.TXT is %d bytes, no temporary left)" % want)
            check(ui.alive(), "the machine answers after the save")
            try:
                ui.link.command("poweroff", timeout=10)
            except Exception:
                pass
            time.sleep(8)
    finally:
        RQ.build_disk = real_build

    # ---- the verdict, off-line --------------------------------------------------
    note = mt("mtype", "-i", img(), "::/NOTE.TXT").stdout
    check(note == b"Hello from Mammoth on UnoDOS", "NOTE.TXT holds exactly what was typed (%r)" % note[:60])
    out = os.path.join(os.path.dirname(RQ.DISK), "mammoth_big_back.txt")
    r = mt("mcopy", "-i", img(), "-o", "::/BIGFILE.TXT", out)
    check(r.returncode == 0, "BIGFILE.TXT pulled back out of the image")
    h = hashlib.sha256()
    with open(big, "rb") as f:
        h.update(b"EDITED AT THE START. ")
        while True:
            b = f.read(1 << 24)
            if not b:
                break
            h.update(b)
        h.update(b"EDITED AT THE END.")
    g = hashlib.sha256()
    n = 0
    if os.path.exists(out):
        with open(out, "rb") as f:
            while True:
                b = f.read(1 << 24)
                if not b:
                    break
                g.update(b)
                n += len(b)
    check(n == size + 39 and g.hexdigest() == h.hexdigest(),
          "the saved file is the original plus the two edits, byte for byte (%d bytes)" % n)
    fat = os.path.join(os.path.dirname(RQ.DISK), "mammoth_fat_check.img")
    subprocess.run(["dd", "if=" + RQ.DISK, "of=" + fat, "bs=1M", "skip=1", "status=none"])
    r = subprocess.run(["fsck.vfat", "-n", fat], capture_output=True)
    check(r.returncode == 0, "fsck.vfat finds the volume clean")
    if r.returncode:
        print(r.stdout.decode(errors="replace")[-800:])
    for p in (big, out, fat):
        try:
            os.remove(p)
        except OSError:
            pass
    print("\n%d checks failed" % len(fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
