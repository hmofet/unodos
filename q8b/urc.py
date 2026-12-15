#!/usr/bin/env python3
"""urc.py - drive UnoDOS on the Q8B from another machine on the LAN.

    python urc.py HOST windows          boot back into Windows, now
    python urc.py HOST linux            boot back into Linux, now
    python urc.py HOST boots            the firmware's boot menu
    python urc.py HOST screen out.png   what is on the desktop
    python urc.py HOST put FILE \\PATH   copy a file onto the stick
    python urc.py HOST <verb> [args]    any URC verb (pc64/REMOTE.md)

HOST is an address or name, `find` to look for the board on this machine's own
/24, or a.b.c.0/24 to look on another one. The router may well give UnoDOS a
different address from the one Windows or Linux has on the same board.

The PIN is the `urc-auth` value in URC.CFG on the stick. It is read from
--pin-file, else $UNODOS_PIN_FILE, else ~/.unodos-q8b.pin, so it never has to
appear on a command line. The wire is plaintext: use it on your own LAN only.
"""
import argparse, concurrent.futures, os, socket, struct, sys, time, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "pc64", "tools"))
from unoauto_remote import UnoAutoLink, qoi_decode      # noqa: E402


def dial(host, pin, port=5099, timeout=10.0):
    """Connect, wait for HELLO, authenticate. Raises on any failure."""
    s = socket.create_connection((host, port), timeout=timeout)
    s.settimeout(None)
    link = UnoAutoLink()
    link.attach_stream(s)
    if not link.wait_hello(timeout):
        raise RuntimeError("connected, but no HELLO from the board")
    link.command("auth", pin, timeout=timeout)
    return link


def find(net, port=5099):
    """Every address on a /24 with the URC port open."""
    if net == "find":
        u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            u.connect(("192.0.2.1", 9))         # sends nothing: picks the interface
            net = u.getsockname()[0]
        finally:
            u.close()
    base = net.split("/")[0].rsplit(".", 1)[0]
    def probe(i):
        h = "%s.%d" % (base, i)
        try:
            socket.create_connection((h, port), 2.5).close()
            return h
        except OSError:
            return None
    with concurrent.futures.ThreadPoolExecutor(64) as ex:
        return [h for h in ex.map(probe, range(1, 255)) if h]


def write_png(path, w, h, rgba):
    raw = b"".join(b"\0" + rgba[y * w * 4:(y + 1) * w * 4] for y in range(h))
    def chunk(t, d):
        c = t + d
        return struct.pack(">I", len(d)) + c + struct.pack(">I", zlib.crc32(c))
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))


def screenshot(link, path, scale=1):
    r = link.screen_grab(scale)
    w, h, rgba = r[:3]
    write_png(path, w, h, bytes(rgba))
    return w, h


def stick_volume(link):
    """The boot stick's volume number (the RAM disk is volume 0)."""
    for v in link.vols():
        if v["kind"] != 0 and v["writable"]:
            return v["vol"]
    raise RuntimeError("no writable volume")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("host")
    ap.add_argument("verb")
    ap.add_argument("args", nargs="*")
    ap.add_argument("--port", type=int, default=5099)
    ap.add_argument("--pin-file", default=os.environ.get("UNODOS_PIN_FILE",
                    os.path.expanduser("~/.unodos-q8b.pin")))
    a = ap.parse_args()
    with open(a.pin_file) as f:
        pin = f.read().strip()
    if a.host == "find" or a.host.endswith("/24"):
        hosts = find(a.host, a.port)
        if len(hosts) != 1:
            sys.exit("no UnoDOS board answered" if not hosts else "several answered: " + " ".join(hosts))
        a.host = hosts[0]
        print("found", a.host, file=sys.stderr)
        time.sleep(1.5)                 # URC serves one client: let the probe go
    link = dial(a.host, pin, a.port)
    try:
        if a.verb in ("windows", "linux"):
            print("\n".join(link.command("bootto", a.verb)))
        elif a.verb == "screen":
            print("%dx%d -> %s" % (*screenshot(link, a.args[0]), a.args[0]))
        elif a.verb == "put":
            link.push_file(stick_volume(link), a.args[1], a.args[0])
            print("ok")
        else:
            print("\n".join(link.command(a.verb, *a.args, timeout=30.0)))
        time.sleep(0.5)                 # let a reboot's answer drain
    finally:
        link.close()


if __name__ == "__main__":
    main()
