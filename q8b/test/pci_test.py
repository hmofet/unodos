#!/usr/bin/env python3
"""q8b/test/pci_test.py - pci_fw.c with a real PCI card behind it, as far as an
emulator can go.

QEMU has no Wi-Fi card. A kernel built with -DQ8B_PCI_TEST lets a wired card
through instead and drives it with pc64's own e1000e driver, with no firmware
network port in the machine. So if the remote channel answers, configuration
space, the BAR address, bus mastering and DMA in both directions all work
through pci_fw.c. What it cannot show: anything about Wi-Fi itself.

    UNO_EXTRA=-DQ8B_PCI_TEST APPS=0 q8b/build.sh     (then, on the build box)
    python3 q8b/test/pci_test.py
"""
import subprocess
import gate

_popen = subprocess.Popen


def popen(a, **k):
    if a[0].startswith("qemu-system"):
        a = [x.replace("virtio-net-pci,netdev=n", "e1000e,netdev=n,romfile=") for x in a]
    return _popen(a, **k)


subprocess.Popen = popen
gate.build()
q, log = gate.start()
try:
    k = gate.raw_link()
    r = k.command("auth", gate.PIN, timeout=15)
    gate.check("the remote channel works over a PCI card", "drive" in r[0], r[0])
    blob = bytes(range(256)) * 1024
    open(gate.W + "/blob.bin", "wb").write(blob)
    gate.check("256 KB arrive intact", k.push_file(1, "BLOB.BIN", gate.W + "/blob.bin", timeout=60))
    k.command("bootto", "windows", timeout=20)
    gate.check("and it still reboots", gate.wait_end(q, log) == ["FAKEOS this is WINDOWS"])
finally:
    if q.poll() is None:
        q.kill()
    q.wait()
subprocess.run(["mcopy", "-n", "-o", "-i", gate.W + "/stick.img@@1M", "::/Q8BLOG.TXT", gate.W + "/q8blog.txt"])
print(gate.text(gate.W + "/q8blog.txt"))
raise SystemExit(1 if gate.fails else 0)
