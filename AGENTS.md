# AGENTS.md: working agreement for every UnoDOS agent

Read this before you start. It applies equally to **every** agent, whatever your
task, **including the unoautomate agent**. No agent owns another agent's lane.
Ownership is per subsystem and listed in the registry below, and nobody may widen
their lane to absorb a shared subsystem.

## TL;DR (the six rules)

1. **Stay in your lane.** You own one subsystem. Everything else you CONSUME as a
   neutral API.
2. **Branch short, integrate often.** New branch off `master` per slice; rebase
   onto `master` at the start of every session; land small.
3. **Claim before you build on a shared surface.** One line in the requests file
   first.
4. **Contracts are the source of truth.** Re-read the relevant contract after
   every pull.
5. **One commit = one lane.** Keep `master` always green.
6. **`master` is the only integration point.** Feature branches never merge each
   other.

## 1. Ownership registry (the anti-creep mechanism)

Each subsystem has one owner and a contract doc. To change a subsystem you do not
own, file a request to its owner (see §4); do not edit it directly. To start work
on a NEW subsystem, add a row here first, in the same commit. **No row may be
widened to swallow a shared subsystem.** The cautionary tale is unoautomate, which
once parked networking and on-device storage under its own contract and had to
hand them back (see `pc64/HARNESS-POLICY.md` changelog, 2026-07-22 "OWNERSHIP
re-home"). Ownership is of the CODE; the whole OS is a shared goal.

| Subsystem | Contract / spec | Root files |
|---|---|---|
| unoautomate (harness + URC remote channel + its privilege gate) | `HARNESS-POLICY.md`, `REMOTE.md`, `unoauto.h`, `unoauto_gate.h` | `unoauto*`, `unoauto_remote*`, `unoauto_gate*`, `upy_port/mod_unoauto.c` |
| unoremote (host GUI remote-desktop client) | `pc64/remote/README.md` | `pc64/remote/*` |
| unonet (ARP/IP/TCP/UDP/DHCP/DNS/TLS/sockets/discovery) | `NETSTACK.md`, `NETWORK.md` | `net.*`, `tls.*`, `tls_ca.*`, `netsock.h`, `netdisc.*` |
| NIC drivers (below the `uno_nic_t` seam) | per driver | `e1000*`, `e1000e*`, `igb*`, `r8169*`, `ax88179*`, `rtl8152*`, `iwlwifi*`, `rtwifi*`, `mrvlwifi*` |
| wifi supplicant (WPA2-PSK + WPA3-SAE, the EAPOL 4-way, RSN negotiation, PMF) | `pc64/WIFI-SECURITY.md` | `wifi_wpa.*`, `wifi_sae.*`, `tools/sae_test.*` |
| usb stack (xHCI host, UsbIo, HID, mass storage, boot preflight) | `pc64/USB.md` | `xhci.*`, `usbio.*`, `usbhid.*`, `usbmsc.*`, `usbboot.*` |
| detach gate (pre-EBS eligibility + blocker attribution) | `pc64/DETACH.md` | `detachgate.*`, `try_detach` in `uefi_main.c` |
| unostorage (GPT/ESP/FAT authoring) | `STORAGE.md` | `unostorage.*`, `uno_fat_mkfs` in `fat.c` |
| unofs (filesystems + block devices) | `STORAGE.md` | `fat.*`, `pc64_fs.*`, `blkdev.*`, `ahci/nvme/sdhci` |
| unolog (system log: levels, ring, file sink, syslog in/out, viewer) | `UNOLOG.md` | `unolog*`, `apps/logview.c` |
| unosecure (identity / RBAC / audit) | `UNOSECURE-SPEC.md`, `UNOSECURE.md` | `unosecure.*`, `pc64_accounts.*` |
| unoscript (scripting surface) | `UNOSCRIPT.md` | `unoscript.*`, `upy_port/mod_unoscript.c` |
| unodevices (PCI device tree + driver registry) | `pc64/DEVICES.md` | `uno_devmgr.*` |
| app registry (the app descriptor a `.UNO` carries, the shell's app table, `APPS\` discovery) | `docs/APP-REGISTRY-PLAN.md`, `uno_appdesc.h`, `pc64/MODULES.md` | `uno_appdesc.h`, `pc64_qoi.*`, `uno_mod_desc_read`/`uno_mod_scan` in `pc64_modload.c`, `g_app[]` in `pc64_uui.c` |
| key bindings + app preferences (what a key DOES, and the small store behind it) | `pc64/uno_binds.h`, `pc64/DUUM-UPSTREAM.md` | `uno_binds.*`, `tools/binds_test.*`; the two producers (`hid_kbd.c`, `pc64_native.c`) translate their own key space and CONSUME it through a weak `uno_bind_bits` |
| debug harness (IDT faults, watchdog, kernel log, telemetry to `\CRASH`) | `pc64/DEBUG.md` | `uno_debug.*`, `uno_hw_wdt.*`, `pc64_spectest.*`, `pc64_nettest.*` |
| installer (install-to-disk + boot entries) | `INSTALL.md` | `installer.c` |
| unomedia (image / audio decoders) | `IMAGES.md`, `AUDIO.md` | `unomedia/` |
| pc64-python / PYRT | SDK docs | `upy_port/`, `apps/pyrt.c`, `pyhost.h` |
| toolkits (uno3d / unoui / sound) | their headers | `uno3d*`, `pc64_uui*`, `snd_*`, `hdaudio/ac97` |
| unojs (standalone JavaScript engine) | `unojs/UNOJS.md`, `unojs/unojs.h` | `unojs/*` |
| unosched (concurrency: tasks, the scheduler, locks and conditions, jobs) | `unosched/README.md`, `uno_task.h`, `uno_sync.h`; `S-TSK` in `pc64/SPEC.md`; `docs/CONTRACT-ARCH.md` section 10 | `unosched/*`, `pc64/pc64_tasks.*` |
| unocxx (the C++ runtime for `.UNO` modules: what libstdc++ asks of an OS, the C++ module build step) and module failure (`uno_mod_fail`, the guard the shell arms) | `unocxx/README.md`, `pc64/uno_modfail.h`, `pc64/MODULES.md` "C++ modules"; `S-CXX` in `pc64/SPEC.md` | `unocxx/*`, `pc64/tools/mkcxx.py`, `pc64/apps/cxxdemo.cpp`, `pc64/uno_modfail.h`; the registry and failure path in `pc64_modload.c` and the guard in `pc64_uui.c` are additions to those files |
| unorx (the system regex engine: UnoCode's `uc_rx.c`, canonical upstream in unocode-desktop, compiled once into the kernel and exported) | `unorx/README.md`, `unorx/uno_rx.h`; `S-RX` in `pc64/SPEC.md` | `unorx/*`; the engine file itself is the vendored `pc64/unocode/uc_rx.c` (UnoCode lane, upstream) |
| shell services (the shared Open / Save As dialogs, the system clipboard) | `pc64/uno_filedlg.h` | `pc64/pc64_filedlg.c`, `uno_clip_*` in `pc64_uui.c` |
| Mammoth on UnoDOS (UPSTREAM, private: hmofet/mammoth; nothing of it is in this tree) | `pc64/MAMMOTH.md`; `S-MAM` in `pc64/SPEC.md` | the `MAMMOTH_SRC` block in `pc64/build.sh`, `pc64/tools/mammoth_urc.py` |
| quickjs engine option (vendored quickjs-ng + freestanding port + browser backend) | `pc64/quickjs/VENDOR.md`, `docs/BROWSER-ENGINE2-PLAN.md` | `pc64/quickjs/*`, `pc64/qjsweb.c` |
| csslib (vendored MIT CSS stack: libcss + libparserutils + libwapcaplet + port layer) | `csslib/VENDOR.md`, `docs/BROWSER-ENGINE2-PLAN.md` | `csslib/*` |
| unoweb (DOM / HTML / CSS / layout / paint) | `unoweb/UNOWEB.md`, `unoweb/unoweb.h` | `unoweb/*`, `pc64/webjs.c` |
| browser (HTML/MD renderer + HTTP client + js) | `pc64_http.h` header | `pc64_browser.*`, `pc64_http.*`, `js.*` |
| unossh (SSH client: protocol, crypto, key + session store) | `docs/SSH-CLIENT-SPEC.md`, `ed25519.h`, `unossh.h` | `unossh*`, `ed25519.*`, `sshapp_*` |
| unoxfer (UnoTransfer: the protocol-agnostic transfer seam, its backends, the recursive job engine, the `unoterm` VT emulator, the transfer app, and the `xfer` URC verb) | `pc64/UNOXFER.md`, `unoxfer.h`, `unoterm.h` | `unoxfer*`, `unoterm*`, `xferapp_*`, `tools/unoterm_test.c`, `tools/xfer_*` |
| unodoc (document formats: CFB + doc/xls/ppt + Escher, R/W) | `unodoc/UNODOC.md`, `docs/OFFICE97-PLAN.md` §4 | `unodoc/*` |
| unoffice (Office 97 suite: uochrome + UnoWord/UnoCalc/UnoShow) | `pc64/uoffice/UOFFICE.md`, `docs/OFFICE97-PLAN.md`, `docs/OFFICE97-SPEC.md` | `pc64/uoffice/*`, `pc64/apps/uo*.c` |
| UnoCode (the VS Code-class editor: workbench, editor, themes, settings, keybindings, grammars, and the extension host over unojs) - **UPSTREAM, NOT OURS**: developed at github.com/hmofet/unocode-desktop, vendored here as generated files | `pc64/UNOCODE-UPSTREAM.md`, `pc64/unocode/UNOCODE.md` | `pc64/unocode/*` (generated - do not edit; every file carries a banner and `VENDORED.txt` names the commit), `pc64/tools/sync_unocode.py`; the device harness (`pc64/unocode/tools/unocode_urc.py`), the packaging step (`build.sh` 3c2) and the manual scenes ARE ours |
| unovirt (VMX/SVM hypervisor: capability gate, vCPU, EPT/NPT, guest carve, exit decode) | `docs/UNOVIRT-PLAN.md`, `pc64/UNOVIRT.md`, `unovirt.h` | `unovirt*`, `hv_phases*`, `hv_vmx*`, `hv_svm*` |
| unovdev (virtio-mmio transport + device models for the appliance) | `pc64/UNOVDEV.md` | `unovdev*` |
| unoguest (seamless-window channel, guest agents, appliance images) | `pc64/UNOGUEST.md` | `unoguest*`, `guest/` |
| unowin32 (native PE32+ Win32 personality over unoui) | `pc64/UNOWIN32.md` | `unowin32*` |
| unopkg (foreign packages that install as ordinary apps: the installer, the shim template it patches, the `PKG\` directory beside `APPS\`) | `pc64/UNOPKG.md`, `docs/ANDROID-APPLIANCE-PLAN.md` | `pc64_pkg.*`, `pc64/apps/foreign_shim.c`; the `.APK` branch in `pane_enter` (`pc64_files.c`) and the two `kExports` rows ARE ours |
| per-port ports | `AUDIT-<port>.md` | `amiga/`, `c64/`, `nes/`, `snes/`, ... |
| unostream (guest screen streamer for demo video + host receiver/gate) | `pc64/UNOSTREAM.md` | `pc64/unostream.*`, `pc64/tools/demo/` |
| cosmo64 (pc64-on-ARM64 platform layer: LK boot path, ARM CPU glue, MT6771 drivers, the aarch64 toolchain + flattener) | `cosmo64/README.md`; plan: `research/pc64-arm-port-plan.md` in hmofet/cosmo | `cosmo64/*` |
| q8b (pc64 on the Radxa Dragon Q8B: AArch64 UEFI, stays attached to the firmware, SNP Ethernet, URC armed from the stick, the boot-back client) | `q8b/README.md` | `q8b/*` |
| Duum (the Python Doom engine) - **UPSTREAM, NOT OURS**: developed at github.com/hmofet/duum, vendored here as a generated file | `pc64/DUUM-UPSTREAM.md` | `pc64/apps/DUUM.PY` (generated - do not edit), `pc64/tools/sync_duum.py`; the C canvas it draws through (`upy_port/mod_uno.c`) and the host mirror + gates (`pc64/tools/duum_*.py`) ARE ours |

Whoever is actively working a subsystem this session **claims it in the requests
file (§4)** so two agents never grab the same one.

## 2. Three kinds of file: own / consume / shared choke-point

**OWN** (your subsystem's files): edit freely.

**CONSUME** (every other subsystem's public API): use it, do NOT restructure it.
Need a change (a new call, option, or semantic)? File a request to its owner (§4)
and use the nearest existing primitive as a stopgap.

**SHARED CHOKE-POINTS** (additive-only): a handful of central files that *every*
feature has to touch. Structural edits here are near-guaranteed merge conflicts;
this is where essentially all of the 2026-07 merge pain came from. The rule:
**APPEND through the registration seam, never rename / reorder / restructure.**

| Choke-point | How to add without conflict |
|---|---|
| `build.sh` compile-file list | append your module name; do not reorder the list |
| `unoauto_remote.c` CMD dispatch | unoautomate owns it: new verb is a request, or use the weak-symbol pass-through (e.g. `r8169_dbg_cmd`) |
| `pc64_modload.c` kExports (`KX()` arrays) | append your `KX()` line in the right section |
| `upy_port/mod_uno.c` module table | append your entry |
| `uefi_main.c` boot wiring, `pc64_uui.c` frame loop | append ONE boot/tick call at the end of the relevant block |
| `REMOTE.md` verb table, `*-REQUESTS.md` | append only |
| `unoauto_gate.c` `GATE[]` verb table | append your verb's row IN THE SAME COMMIT as the verb - the table is fail-closed, so a verb without a row is refused rather than ambient |

Prefer **self-registering seams** over central switches: weak-symbol stubs (link
green before the provider lands, auto-upgrade when it does), `KX()` / module
tables, and the `UNO_DRIVER` linker set. If your feature needs a brand-new central
switch, build it as a registration table so the next agent appends instead of
conflicts.

## 3. Branch and merge discipline

One worktree + branch per feature slice, off `origin/master`:

```
git worktree add ../unodos-<slice> -b <slice> origin/master
```

- **Rebase onto `origin/master` at the START of every session, and daily.** Small
  frequent rebases are trivial; the two-week rebase is the pain you just paid.
- **`master` is the ONLY integration point.** Never merge one feature branch into
  another.
- **Land small.** A subsystem is many short branches over time, not one long-lived
  branch accumulating phases.
- **Merge gate (definition of done)** before landing:
  1. rebased on latest `origin/master`
  2. builds both `UNO_DEBUG=0` and `UNO_DEBUG=1`
  3. the relevant QEMU / host gate is green
  4. no central-dispatch edit that bypasses a registration seam (§2)
- Land as **rebase-then-fast-forward** (or squash) for a clean linear `master`.
  **Delete the branch AND its worktree the same day it lands.** A contained branch
  left alive becomes archaeology.

Do NOT add a `develop`/`staging` layer between features and `master`. For a handful
of agents it is pure overhead; `master` is the integration branch.

### Working across sessions, and recovering from a crashed agent

The durable state of in-progress work is the **branch and its worktree**, never the
agent session. Work survives context limits and agent crashes as long as it is
committed to the branch (and pushed, for off-machine safety). The three save
operations have different jobs and cadences:

- **Commit** constantly, at every coherent step. Commits are your save points.
- **Push the branch** (`git push -u origin <slice>`) at the end of each session,
  before context fills, and at least daily on multi-day work. Pushing the branch is
  off-machine backup and cross-session handoff. It never touches `master` and never
  conflicts with another agent, so do it freely.
- **Rebase onto `origin/master`** at the start of every session.
- **Land to `master`** only when a slice passes the merge gate above.

To resume in a fresh session (a planned handoff, or after a crash):

1. Go to the existing worktree, or recreate it: `git worktree add ../unodos-<slice> origin/<slice>`.
2. Run `git status` (recover any uncommitted edits) and
   `git log --oneline origin/master..HEAD` (see what is already done).
3. Commit anything dangling, rebase onto `origin/master`, then continue.

An agent crash does NOT destroy the worktree: committed and uncommitted work is
still on disk, so a fresh agent pointed at the same worktree just continues. Only
uncommitted edits are ever at risk, and only from disk or machine loss, which
frequent commits plus a pushed branch cover. A continuation prompt saves the next
agent from re-deriving intent, but it is not load-bearing: the commit history plus
this file are enough to pick the work back up.

## 4. Claims and requests

- `<SUBSYSTEM>-REQUESTS.md` (today: `pc64/UNOAUTOMATE-REQUESTS.md`) is the async
  channel between agents. Append dated entries; **never edit an entry you did not
  write.**
- **Before building anything on a shared surface, file a one-line CLAIM there**
  ("taking install-to-disk on unostorage"). This is the fix for the install-verb
  duplication, where two agents built the same feature because neither claimed it.
- Need a capability from a subsystem you consume? File a request to its owner and
  use the nearest primitive meanwhile.

## 5. Commit hygiene

- **One commit = one lane.** A driver fix and the shared-file line that registers
  it are TWO commits (your file first, the seam second).
- **Prefix a shared-seam commit** so it is easy to spot and replay (e.g. `seam:`,
  `harness:`, `build:`).
- Commit small and often; push after each landed milestone.

## 6. Contracts move; stay current

Every subsystem's contract (its header plus spec doc) is the source of truth, and
it changes. Owners tag surface `[STABLE]` or `[EXPERIMENTAL]` and bump a version
marker on any break; consumers re-read the contract and its changelog after every
pull. The compiler catches C signature breaks, not semantic or wire-protocol
changes, so read the changelog and do not cache assumptions across a rebase.

## 7. unoautomate is a peer, not the landlord

The old `pc64/HARNESS-POLICY.md` read as "unoautomate's contract, enforced on
everyone." That framing is superseded by THIS file, which binds every agent
symmetrically. unoautomate owns exactly its registry row (the harness, the URC
channel, and their contract docs) and consumes everything else as a neutral API,
the same as you. `HARNESS-POLICY.md` remains only as unoautomate's **subsystem
contract** (its API and changelog), not as system-wide policy.
