# UnoDOS on the Radxa Dragon Q8B

The pc64 desktop, compiled for AArch64 and started by the board's own UEFI
firmware from a USB stick. The internal disks are never touched: UnoDOS sees a
RAM disk and the stick, and nothing else.

Windows stays first in the boot order. UnoDOS is started once at a time, and
every ordinary way out of it (the remote command, a crash, a hang) lands in Windows,
unless you asked for Linux. After a power cut the firmware repeats the last one-time
start instead, so the board comes back in UnoDOS.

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
  the same timer. The exception is a stalled bus access (a register of a block
  whose clock is off): nothing on the board recovers from it but a power cut.
- It runs on one core, on a 1 MB stack of its own (`cpu.s`).
- DHCP sends the client id Windows sends, so the board keeps one address.

## What is missing

- The headphone jack. Sound comes out of HDMI only; see below.
- Wi-Fi: nothing is soldered to the board; it has an empty M.2 E-key slot. With
  no cable, UnoDOS looks there for a card pc64 has a driver for (Intel 8000 to
  AX210, some Realtek and Marvell; firmware and `WIFI.CFG` as in
  `pc64/NETWORK.md`). **No card has been tried.** Only the PCI side is tested, in
  an emulator, with a wired card (`test/pci_test.py`).
- Bluetooth: no driver.
- Studio and C programs: their compiler emits x86-64 only. Python works.
- Installing to a disk: the installer offers no targets, on purpose.
- The Linux and Android appliances: no hypervisor support here.

## The GPU

`gpu.c` runs the board's Adreno 690. It scales the desktop onto the screen and draws
`uno3d`'s triangles (`u3d_adreno.c`), so Runner 3D runs at the desktop's full size
instead of a quarter of the screen's width and height.

It needs three Qualcomm files, which are not in this repository:

    GPUFW=<folder with a660_gmu.bin, a660_sqe.fw, qcdxkmsuc8280.mbn> ... sh q8b/deploy.sh

`deploy.sh` puts them in `\GPU` on the stick, where they stay. The first two are in
linux-firmware; the third is signed for this SoC and comes with the board's Windows or
Linux. Without them, or if any step of the start fails, the CPU draws as before. If the
GPU stops answering later, the CPU takes over in the middle of the session.

Measured on the board, 960x540 desktop on a 1920x1080 screen (2026-12-15):

| | CPU | GPU |
|---|---|---|
| 2,000 large triangles, one frame | 23.3 ms | 1.4 ms |
| 8,000 small triangles, one frame | not measured | 1.8 ms |
| show a fully changed desktop | 3.5 ms | 2.4 ms |
| show 100 changed rows | 1.7 ms | 1.4 ms |

The last two include a fixed 1 ms pause and the search for what changed, which the CPU
does either way. Read back from the screen, every pixel was right. A 3D frame drawn both
ways differed in 44 of 518,400 pixels. In Runner 3D the two differ a little more where the
walls meet the floor and ceiling: those triangles are very long, and the CPU's depth
values run out of precision there first.

**If a start hangs the board.** A wrong access can stall the bus (see above), and a board
that does that at every boot cannot be reached. So `gpu.c` writes `\GPU\STATE.TXT` before
it starts the GPU and again after. If the file still says "starting" at the next boot, the
GPU stays off until you delete the file.

The released build started the GPU in 20 of 20 boots in a row (2026-12-15), in 8 or 9 ms.

Three rules the driver follows:

- Calls into TrustZone can be interrupted. One that returns 1 must be resumed, not made
  again. Getting this wrong hung the board on some boots and not on others.
- Finish each register access before the next one (`dsb`). The CPU orders accesses within
  one device only, and here one device switches on the clock of another.
- Never start the GPU twice in one boot. That hung the board too.

Limits: plain shaded triangles only, no textures, and the GPU's power stays on.

## Sound

Sound comes out of the HDMI port at 48 kHz stereo (`adsp.c`). The processor cannot
reach the audio hardware; the audio DSP owns it. The board's firmware has already
started that DSP, so no Qualcomm firmware is needed. `adsp.c` opens an audio channel
through the firmware's own link service and sends the commands Linux sends on the
same board.

Tested on the board (2026-12-15): test tones heard from the monitor. The Music app
then played tunes, MIDI and MP3 for over ten minutes, with steady timing each time it
was measured, and a reboot during playback worked.

Limits:

- It starts once, at boot. With no picture on HDMI then, there is no sound until the
  next boot.
- Tried with one monitor. The clock setting assumes the display link runs at
  8.1 Gb/s per lane; on a slower link the sound may be missing or wrong.
- The headphone jack is a separate codec (WCD9385) and is not started.

Never take the DSP link's rings over from the firmware. An earlier version did, and
the board froze within about a minute, both times, until the power was cut: the
firmware uses that link for USB-C power.

Two facts about this firmware that matter beyond sound: boot settings are saved
only by the firmware's own reset, so after a power cut the board repeats its
last one-time boot (UnoDOS, if that is what was cut); and the SoC's hardware
watchdog stops the board rather than resetting it.

To log what the DSP answers: `UNO_EXTRA=-DADSP_TRACE q8b/build.sh`.

## Files

| | |
|---|---|
| `native.c`, `cpu.s` | entry, time, reset, watchdog |
| `net_snp.c` | the network card, over SNP; a card in the M.2 slot when there is no cable |
| `pci_fw.c` | PCI for pc64's Wi-Fi drivers, over the firmware; shows Wi-Fi cards only |
| `adsp.c` | sound through the audio DSP, out of HDMI |
| `urc.c` | the remote channel's platform half, `URC.CFG`, the log (`\Q8BLOG.TXT`) |
| `entropy.c` | random numbers from the firmware |
| `stubs.c` | the PC hardware this board does not have |
| `pyregs.s` | MicroPython's register scan |
| `probe/` | the firmware survey that came first |
| `wipe-stick.ps1` | prepares a stick: ERASES it |
