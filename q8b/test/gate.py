#!/usr/bin/env python3
"""q8b/test/gate.py - the Q8B image under AArch64 UEFI (QEMU + AAVMF), end to end.

Runs ON the Linux build box, after mk.sh. It builds a machine shaped like the
real one: an internal disk that owns the boot order ("Windows Boot Manager",
"Radxa OS"), and UnoDOS on a USB stick started once through BootNext. Then it
dials the remote channel and checks the parts a person cannot easily repair on
a headless board:

  auth    no PIN, a wrong PIN and a refused verb are refused; the PIN works
  fence   only the RAM disk and the stick are visible, never the internal disk
  disk    a file pushed over URC survives on the stick
  apps    every installed app opens
  boot    `bootto windows` and `bootto linux` reach exactly that system
  shut    no PIN or a malformed one means no channel; no urc-system, no reboot

    python3 gate.py [--shots DIR] [--keep]
"""
import argparse, os, shutil, socket, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
Q8B = os.path.dirname(HERE)
B = os.path.join(Q8B, "build")
W = os.path.join(B, "gate")
sys.path.insert(0, Q8B)
import urc                                                          # noqa: E402

PIN, PORT, MIB = "k7Qp2x", 5598, 1 << 20
FW = "/usr/share/AAVMF/AAVMF_CODE.no-secboot.fd"
FWV = "/usr/share/AAVMF/AAVMF_VARS.fd"
fails = []


def sh(*a): subprocess.run(a, check=True, stdout=subprocess.DEVNULL)


def check(name, ok, note=""):
    print("  %-4s %s%s" % ("ok" if ok else "FAIL", name, "  (%s)" % note if note else ""), flush=True)
    if not ok:
        fails.append(name)


def disk(path, mib, label, tree):
    """A GPT disk with one FAT32 partition holding `tree`."""
    fat = path + ".fat"
    secs = mib * 2048 - 4096
    for p, n in ((path, mib * MIB), (fat, secs * 512)):
        with open(p, "wb") as f:
            f.truncate(n)
    sh("sgdisk", "-n", "1:2048:%d" % (2048 + secs - 1), "-t", "1:0700", "-c", "1:" + label, path)
    sh("mformat", "-i", fat, "-F", "-v", label, "::")
    for e in sorted(os.listdir(tree)):
        sh("mcopy", "-s", "-i", fat, os.path.join(tree, e), "::/")
    with open(fat, "rb") as s, open(path, "r+b") as d:
        d.seek(MIB)
        shutil.copyfileobj(s, d, MIB)
    os.remove(fat)


def build():
    shutil.rmtree(W, ignore_errors=True)
    os.makedirs(W + "/fake/EFI/BOOT")
    cc = sorted(p for p in os.listdir("/opt") if p.startswith("llvm-mingw"))[-1]
    cc = "/opt/%s/bin/aarch64-w64-mingw32-clang" % cc
    for role, out in (("SETUP", "EFI/BOOT/BOOTAA64.EFI"), ("WIN", "WIN.EFI"), ("LIN", "LIN.EFI")):
        sh(cc, "-O2", "-ffreestanding", "-fshort-wchar", "-fno-builtin", "-mstrict-align", "-nostdlib", "-w",
           "-DROLE_" + role, "-Wl,--subsystem,efi_application", "-e", "efi_main", "-Wl,--dynamicbase",
           "-o", "%s/fake/%s" % (W, out), HERE + "/fakeos.c")
    shutil.copytree(B + "/esp", W + "/esp")
    with open(W + "/esp/URC.CFG", "w") as f:
        f.write("# test\r\nurc-auth=%s\r\nurc-system\r\n" % PIN)
    disk(W + "/internal.img", 64, "INTERNAL", W + "/fake")
    disk(W + "/stick.img", 256, "UNODOS", W + "/esp")


def start():
    shutil.copy(FWV, W + "/vars.fd")
    log = W + "/serial.txt"
    if os.path.exists(log):
        os.remove(log)
    q = subprocess.Popen([
        "qemu-system-aarch64", "-M", "virt", "-cpu", "cortex-a76", "-m", "4G", "-display", "none",
        "-drive", "if=pflash,format=raw,readonly=on,file=" + FW,
        "-drive", "if=pflash,format=raw,file=%s/vars.fd" % W,
        "-drive", "if=none,id=int,format=raw,file=%s/internal.img" % W,
        "-device", "virtio-blk-pci,drive=int",
        "-device", "qemu-xhci", "-device", "usb-kbd", "-device", "usb-tablet",
        "-drive", "if=none,id=usb,format=raw,file=%s/stick.img" % W,
        "-device", "usb-storage,drive=usb",
        "-device", "virtio-rng-pci", "-device", "ramfb",
        "-netdev", "user,id=n,hostfwd=tcp:127.0.0.1:%d-:5099" % PORT,
        "-device", "virtio-net-pci,netdev=n",
        "-serial", "file:" + log, "-monitor", "none"],
        stderr=open(W + "/qemu.txt", "w"))
    return q, log


def text(p):
    try:
        return open(p, "rb").read().decode("latin1")
    except OSError:
        return ""


def raw_link(timeout=240):
    """An UNAUTHENTICATED link, once the guest answers."""
    end = time.time() + timeout
    while time.time() < end:
        try:
            s = socket.create_connection(("127.0.0.1", PORT), timeout=5)
            s.settimeout(None)
            k = urc.UnoAutoLink()
            k.attach_stream(s)
            if k.wait_hello(6):
                return k
            k.close()
        except OSError:
            pass
        time.sleep(2)
    raise SystemExit("FAIL: the remote channel never opened; see %s/serial.txt" % W)


def refused(link, *cmd):
    try:
        link.command(*cmd, timeout=15)
        return ""
    except RuntimeError as e:
        return str(e) or "err"


def wait_end(q, log, secs=180):
    end = time.time() + secs
    while time.time() < end and q.poll() is None:
        time.sleep(1)
    ended = q.poll() is not None
    if not ended:
        q.kill()
    return [l for l in text(log).splitlines() if "FAKEOS this is" in l]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--shots")
    ap.add_argument("--keep", action="store_true")
    a = ap.parse_args()
    build()

    print("[boot 1] auth, fence, disk, apps, then bootto windows", flush=True)
    t0 = time.time()
    q, log = start()
    try:
        k = raw_link()
        print("  (channel open after %.0f s)" % (time.time() - t0))
        check("setup ran and BootNext started the stick", "FAKEOS setup done" in text(log))
        check("a verb before auth is refused", "auth" in refused(k, "uptime"))
        check("bootto before auth is refused", "auth" in refused(k, "bootto", "windows"))
        check("a wrong PIN is refused", bool(refused(k, "auth", "000000")))
        r = k.command("auth", PIN, timeout=15)
        check("the PIN is accepted with all three powers", "observe drive system" in r[0], r[0])

        b = k.command("boots")
        check("boots lists the menu in order",
              [l.split(None, 2)[2] for l in b][:3] == ["Windows Boot Manager", "Radxa OS", "UnoDOS"], " / ".join(b))
        check("an unknown name does not reboot", "no such" in refused(k, "bootto", "plan9"))
        v = k.vols()
        check("only RAM and the stick are visible", len(v) == 2 and v[1]["name"].strip() == "UNODOS", str(v))
        d = k.command("disks")
        check("the internal disk is not offered", len(d) == 1, " / ".join(d))

        blob = os.urandom(70000)
        with open(W + "/blob.bin", "wb") as f:
            f.write(blob)
        check("a pushed file verifies", k.push_file(1, "BLOB.BIN", W + "/blob.bin", timeout=30))

        names = k.command("apps", "list")
        n = len(names)
        # the slots for a program the user compiles: empty until there is one
        empty = [i for i in range(n) if names[i].split()[0] in ("userapp", "pyapp")]
        check("the two user-program slots say they are empty",
              len(empty) == 2 and all(refused(k, "launch", i) == "no-app" for i in empty))
        bad = []
        if a.shots:
            os.makedirs(a.shots, exist_ok=True)
            print("  desktop %dx%d" % urc.screenshot(k, a.shots + "/desktop.png"))
        for i in range(n):
            if i in empty:
                continue
            try:
                k.command("launch", i, timeout=40)
                time.sleep(1.5)
                if a.shots:
                    urc.screenshot(k, "%s/app%02d.png" % (a.shots, i))
                k.command("close", timeout=40)
            except (RuntimeError, TimeoutError) as e:
                bad.append("%s: %s" % (names[i], e))
            if not k.alive():
                bad.append("%s: DEAD" % names[i])
                break
        check("all %d apps open and close" % (n - len(empty)), not bad, "; ".join(bad))

        r = k.command("py", "print(sum(range(101)), 7/2)", timeout=40)
        check("Python runs", "5050 3.5" in " ".join(r), " ".join(r))

        t1 = time.time(); u1 = int(k.command("uptime")[0]); time.sleep(5)
        u2 = int(k.command("uptime")[0]); dt = (time.time() - t1) * 1000
        check("the clock runs at the right speed", abs((u2 - u1) - dt) < 400, "%d vs %d ms" % (u2 - u1, dt))

        print("  bootto:", k.command("bootto", "windows", timeout=20)[0])
        got = wait_end(q, log)
        check("bootto windows reached Windows", got == ["FAKEOS this is WINDOWS"], str(got))
    finally:
        if q.poll() is None:
            q.kill()
    fat = W + "/stick.img@@1M"
    subprocess.run(["mcopy", "-n", "-o", "-i", fat, "::/BLOB.BIN", W + "/back.bin"])
    same = os.path.exists(W + "/back.bin") and open(W + "/back.bin", "rb").read() == blob
    check("the pushed file is on the stick, byte for byte", same)
    subprocess.run(["mcopy", "-n", "-o", "-i", fat, "::/Q8BLOG.TXT", W + "/q8blog.txt"])
    print("  --- Q8BLOG.TXT ---\n" + text(W + "/q8blog.txt"))

    print("[boot 2] bootto linux", flush=True)
    q, log = start()
    try:
        k = raw_link()
        k.command("auth", PIN, timeout=15)
        print("  bootto:", k.command("bootto", "linux", timeout=20)[0])
        got = wait_end(q, log)
        check("bootto linux reached Linux", got == ["FAKEOS this is LINUX"], str(got))
    finally:
        if q.poll() is None:
            q.kill()

    def cfg(body):
        with open(W + "/cfg", "w") as f:
            f.write(body)
        sh("mcopy", "-o", "-i", fat, W + "/cfg", "::/URC.CFG")

    print("[boot 3] a PIN without urc-system", flush=True)
    cfg("urc-auth=%s\r\n" % PIN)
    q, log = start()
    try:
        k = raw_link()
        r = k.command("auth", PIN, timeout=15)
        check("the link may look and drive, no more", "system" not in r[0] and "drive" in r[0], r[0])
        check("it cannot reboot the machine",
              bool(refused(k, "bootto", "windows")) and bool(refused(k, "reboot")) and k.alive())
    finally:
        q.kill(); q.wait()

    for body, why in (("# no pin\r\nurc-system\r\n", "no PIN"), ("urc-auth=abc\r\nurc-system\r\n", "a 3-character PIN")):
        print("[boot] %s: the channel must stay shut" % why, flush=True)
        cfg(body)
        q, log = start()
        try:
            end = time.time() + 60          # it opens after about 20 s when it opens
            hello = False
            while time.time() < end and not hello:
                try:
                    s = socket.create_connection(("127.0.0.1", PORT), timeout=3)
                    s.settimeout(3)
                    hello = bool(s.recv(16))    # QEMU accepts for the guest; only HELLO counts
                    s.close()
                except OSError:
                    pass
                time.sleep(2)
            check("%s: shut" % why, not hello and "Exception" not in text(log) and "handoff" in text(log))
        finally:
            q.kill(); q.wait()
        sh("mcopy", "-o", "-i", fat, "::/Q8BLOG.TXT", W + "/q8blog.txt")
        check("%s: and the machine itself was up and said so" % why, "urc: closed" in text(W + "/q8blog.txt"))

    if not a.keep:
        for f in ("internal.img", "stick.img"):
            os.remove(os.path.join(W, f))
    print("GATE %s" % ("FAIL: " + ", ".join(fails) if fails else "PASS"))
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
