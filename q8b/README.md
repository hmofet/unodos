# UnoDOS on the Radxa Dragon Q8B

The pc64 desktop, compiled for AArch64 and started by the board's own UEFI
firmware from a USB stick. The internal disks are never touched: UnoDOS sees a
RAM disk and the stick, and nothing else.

Windows stays first in the boot order. UnoDOS is started once at a time, and
every way out of it (the remote command, a crash, a hang, a power cut) lands in
Windows, unless you asked for Linux.

## Using it

| To | Run |
|---|---|
| start UnoDOS, from the board's Windows (elevated) | `boot-unodos.ps1 -Reboot` |
| boot back into Windows | `python q8b/urc.py find windows` |
| boot back into Linux | `python q8b/urc.py find linux` |
| see the desktop | `python q8b/urc.py find screen desk.png` |
| copy a file onto the stick | `python q8b/urc.py find put FILE PATH` |
| any other verb (`pc64/REMOTE.md`) | `python q8b/urc.py find <verb> ...` |

`find` searches this machine's own /24 for the board; an address works too. With
a keyboard on the board, the firmware's F12 menu also starts the stick, and
Start > Restart leaves it.

`boot-unodos.ps1` adds one firmware boot entry, "UnoDOS", the first time it
runs. `boot-unodos.ps1 -Remove` deletes it.

## The remote channel

URC listens on TCP 5099 about 20 to 30 seconds after power-on, with pc64's
production rules: authenticate first, a power per verb. On a PC a person arms
it at the console. This board has no console, so the PIN is in `\URC.CFG` on
the stick:

    urc-auth=<6 characters>     no PIN, or one of another length: no channel
    urc-system                  also allow reboot, bootto, put, py

Three wrong PINs shut the channel for five minutes. **The wire is plaintext**,
so this is for a LAN you trust, and anyone holding the stick can read the PIN.
The client reads its copy from `~/.unodos-q8b.pin`.

`bootto` sets the firmware's one-time `BootNext` and resets only if the firmware
accepted it. The permanent boot order is not changed.

## Building and testing

    BUILDHOST=<linux box> sh q8b/build.sh                  # needs llvm-mingw in /opt
    BUILDHOST=<linux box> BOARD=<ssh name> sh q8b/deploy.sh   # board in Windows

On the build box, `python3 q8b/test/gate.py` boots the image under QEMU's
AArch64 UEFI next to a fake internal disk that owns the boot order. It checks
authentication, the disk fence, every app, Python, the clock, both boot-backs,
and that the channel stays shut without a valid PIN.

A firmware crash prints an address. Subtract the `image` address printed just
above it, add `0x140000000`, and look in `llvm-objdump -d BOOTAA64.EFI`.

## How it differs from pc64 on a PC

- **It never calls ExitBootServices.** Display (GOP `Blt`), keyboard, mouse,
  stick, clock, random numbers and Ethernet (SNP) are all the firmware's.
- **The firmware watchdog stays armed** (240 s) and is pushed back every few
  seconds by the running shell, so a hang ends in a reset. URC's `guard` uses
  the same timer.
- It runs on one core, on a 1 MB stack of its own (`cpu.s`).
- DHCP sends the client id Windows sends, so the board keeps one address.

## What is missing

- Sound: no driver. Music and UnoAmp open but are silent.
- Wi-Fi, Bluetooth and the GPU: no drivers. 3D is software rendered.
- Studio and C programs: their compiler emits x86-64 only. Python works.
- Installing to a disk: the installer offers no targets, on purpose.
- The Linux and Android appliances: no hypervisor support here.

## Files

| | |
|---|---|
| `native.c`, `cpu.s` | entry, time, reset, watchdog |
| `net_snp.c` | the network card, over SNP |
| `urc.c` | the remote channel's platform half, `URC.CFG`, the log (`\Q8BLOG.TXT`) |
| `entropy.c` | random numbers from the firmware |
| `stubs.c` | the PC hardware this board does not have |
| `pyregs.s` | MicroPython's register scan |
| `probe/` | the firmware survey that came first |
| `wipe-stick.ps1` | prepares a stick: ERASES it |
