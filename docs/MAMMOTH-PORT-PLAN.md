# Porting Mammoth to UnoDOS, and the OS work it needs

Status: **DESIGN, DECISIONS MADE**, 2026-11-27 (section 7). Nothing in this
document is built. It exists to answer one question before any code is written: of the
things Mammoth needs that pc64 does not have, which should become UnoDOS
features and which should stay inside the Mammoth module.

Mammoth is the large-file text editor at `hmofet/mammoth` (private): a portable
C++17 engine (`core/`), a shared editing surface (`ui/`), and front ends for
Windows, Linux (GTK) and macOS (Cocoa). Its headline requirement is opening and
editing files in the hundreds of gigabytes.

## 1. Summary

A feasibility spike (section 3) compiled the engine for pc64 and listed what it
could not resolve. The gaps fall into eleven groups. The recommendation:

| # | Gap | Verdict | Lane | Rough size |
|---|-----|---------|------|-----------|
| 4.1 | File handles, 64-bit offsets, positional write, truncate, replace | **UnoDOS** | unofs | 700 lines + tests |
| 4.2 | Long file names, directory iteration | **UnoDOS** (read now, write later) | unofs | 150 read, 250 write |
| 4.3 | Files over 4 GiB (exFAT behind a build flag; NTFS read) | **UnoDOS**, after 4.1 | unofs | exFAT 800 read + 1200 write; NTFS read 2500 |
| 4.4 | Background work (cooperative tasks) | **UnoDOS** | unosched (new pc64 tier) | 600 lines + tests |
| 4.5 | C++ runtime for `.UNO` modules | **UnoDOS** | new: unocxx | 900 lines + build step |
| 4.6 | libc surface (wide char, `strtod`, double math) | **UnoDOS** | pc64_libc (append) | 300 lines |
| 4.7 | C++ exceptions | **Not now.** Build without them | - | (900 if ever) |
| 4.8 | Regular expressions | **UnoDOS**: promote UnoCode's engine to a shared service | new: unorx (from `uc_rx.c`) | 300 to 400 |
| 4.9 | Heap (32 MB static arena) | **UnoDOS**, small first step | pc64_libc | 150 lines |
| 4.10 | Recoverable module failure (`abort` hangs the machine) | **UnoDOS** | module loader + debug harness | 200 lines |
| 4.11 | Shell services: file dialog, clipboard | **UnoDOS** | toolkits | 450 lines |

What stays in Mammoth is small and is what a port should be: a
`platform_unodos.cpp` (about 200 lines over 4.1), a UnoDOS front end over the
existing `ui/EditorView` (about 1500 to 2000 lines, the size of the GTK one),
and one upstream change to put regex behind an interface.

**The case for doing it in UnoDOS.** The one-off route writes almost all of the
same code anyway: a module-private green-thread switcher, a module-private C++
runtime, and kernel file handles (which cannot be private at all). Placing that
code where other apps can reach it costs perhaps a quarter more, mostly tests
and contract docs. In return:

- file handles fix random access for the media player and every app that
  streams (today each seek re-walks the cluster chain from a single cursor);
- cooperative tasks give every tick-sliced state machine in the OS a
  straight-line alternative (the Wi-Fi join freeze and the wedged-TCP poll loop
  were both this problem);
- a C++ runtime makes the next C++ engine a port instead of a rewrite.

**What cannot be done cheaply.** Files over 4 GiB need a second filesystem
(4.3). Until that lands, a UnoDOS Mammoth edits files up to FAT32's limit of
4 GiB minus one byte. Today's API stops at 2 GiB because offsets are `long`,
which is 32 bits on this toolchain.

## 2. What Mammoth asks of a platform

From `core/platform.h` and the engine sources at `f3ffa69`:

1. **Files by handle, positional I/O, 64-bit offsets.** `pread`/`pwrite` at any
   offset, `size`, `truncate`, `flush`. A temp file created beside the target.
   `replaceFile(temp, target)` that works while the old target is still open
   for reading, with the old bytes staying readable through the open handle
   until it closes. Delete-on-close.
2. **A background thread.** `FileSource` indexes newlines on a `std::thread`
   (one count per 256 KiB chunk) while the UI stays live. Three mutexes guard
   the index and the block cache. Cancellation is by `std::atomic<bool>`.
3. **The C++17 standard library.** `vector`, `string`, `u16string`,
   `shared_ptr` (with `dynamic_pointer_cast`, so RTTI), `unique_ptr`,
   `function`, `unordered_map`, `optional`, `chrono`, `mt19937_64`.
4. **`std::wregex`** for regex search, with a `try`/`catch` around compile.
5. **A front end** that supplies text measurement and painting and turns input
   into `EditorView` calls. This is the seam the GTK and Cocoa front ends use.

Memory is modest when the budgets are set for a small machine: the newline
index is 8 bytes per 256 KiB (3.2 MB for a 100 GB file), the block cache is
64 KiB blocks, and the typed-text store and the sort/dedup budgets are
parameters.

## 3. The spike (2026-11-27, buildhost)

`g++-mingw-w64-x86-64` (GCC 13-win32, the same compiler family pc64 already
builds with) was installed on buildhost; it was not there before. The engine and
`ui/` were compiled with:

```
x86_64-w64-mingw32-g++ -std=c++17 -O2 -fno-exceptions -fno-stack-protector \
    -mno-stack-arg-probe -mno-red-zone
```

Results:

- 13 of 14 files compile unchanged. `core/search.cpp` fails, only because of
  its `catch (const std::regex_error&)`.
- A partial link (`-r`) against `libstdc++.a`, `libsupc++.a` and `libgcc.a`
  gives 762 KB of text for everything, before section garbage collection.
- What remains unresolved, outside Mammoth's own platform layer:
  - **33 Win32 calls** for threads, locks, condition variables and TLS
    (`CreateThread`, `EnterCriticalSection`, `SleepConditionVariableCS`,
    `TlsAlloc`, `WaitForSingleObject`, ...). This is libstdc++'s win32 thread
    model.
  - **5 unwinder calls** (`RaiseException`, `RtlCaptureContext`,
    `RtlLookupFunctionEntry`, `RtlUnwindEx`, `RtlVirtualUnwind`). Pulled in by
    library code that can throw even when the application cannot.
  - **39 C library symbols**. The kernel already exports about half
    (`malloc`, `memcpy`, `strlen`, `strtoul`, ...). Missing: `strtod`,
    `log` (double), `wcslen`, `towlower`, `iswdigit`, `isalnum`, `strerror`,
    `getenv`, `gettimeofday`, `rand_s`, `atexit`, a `stderr` to `fputs` to.

Caveats: this was a partial link, not a loadable module, and the `-r` output
also listed some COMDAT template symbols as undefined, which a real DLL link
has to settle. Nothing was run. The spike tree is `buildhost:/scratch/mammoth-unodos/spike`
and is disposable; the full symbol list is in the appendix.

## 4. The gaps

Each entry: what pc64 has today, what Mammoth needs, who else gains, the
options, and the recommendation.

### 4.1 File handles (unofs)

**Today.** `pc64_fs.h` addresses files by `(vol, name)` on every call.
`uno_fs_read_at(vol, name, long off, buf, long max)` is the only positional
call; `uno_fs_write` replaces a whole file from one buffer. There is no open,
no positional write, no truncate, no append. Offsets and sizes are `long`
(32 bits), so 2 GiB is the ceiling. `uno_fat_read_at` keeps one sequential
cursor for the whole system (`seq_hit`), so a read that is not a continuation
of the previous one walks the chain from the first cluster: up to a million FAT
lookups for a seek near the end of a 4 GiB file.

**Needed.** Everything in section 2 item 1.

**Who else gains.** The media player and UnoAmp (seeking), the browser's
downloads and unoxfer (writing a file as it arrives instead of holding it in
RAM), the installer's disk clone (its copy buffer must currently be at least as
large as the largest file), unolog's file sink (append).

**Proposal.** Add to `pc64_fs.h`, existing calls unchanged:

```c
typedef struct uno_file uno_file;                 /* opaque */
#define UNO_O_READ   0
#define UNO_O_RDWR   1
#define UNO_O_CREATE 2        /* with RDWR: create if missing */
#define UNO_O_TRUNC  4
#define UNO_O_TEMP   8        /* delete when the last handle closes */

uno_file *uno_fs_open(int vol, const char *path, int mode);
void      uno_fs_close(uno_file *f);
long long uno_fs_fsize(uno_file *f);
long      uno_fs_pread(uno_file *f, unsigned long long off, void *buf, long n);
long      uno_fs_pwrite(uno_file *f, unsigned long long off, const void *buf, long n);
int       uno_fs_ftruncate(uno_file *f, unsigned long long size);
int       uno_fs_fsync(uno_file *f);
int       uno_fs_replace(int vol, const char *from, const char *to);
int       uno_fs_remove(int vol, const char *path);
long long uno_fs_free_bytes(int vol);
```

Design points:

- **A per-volume ops table.** `pc64_fs.c` switches on `KIND_RAM / KIND_FAT /
  KIND_FW` in every function today. The handle calls go through a
  `struct uno_fsops` per mounted volume instead, which is what lets exFAT
  (4.3) arrive as a new file rather than as a fourth arm in every switch. The
  old calls keep their switches until someone has a reason to move them.
- **A cluster map per handle.** Record every Nth cluster of the chain as it is
  walked (N around 256). A seek becomes one array lookup plus at most N FAT
  reads. Contiguous files collapse to an extent.
- **Replace with an open reader.** FAT has no inodes, so "the old data stays
  readable until the handle closes" has to be made. `uno_fs_replace` rewrites
  the directory entry to point at the new chain and puts the old chain on a
  deferred-free list keyed by first cluster; the chain is freed when the last
  handle on it closes. A crash in that window leaks clusters and corrupts
  nothing. A sweep at mount can reclaim them later; it is not required for
  correctness.
- **Size on disk.** The directory entry's size is written at `fsync` and
  `close`, not on every `pwrite`. A crash mid-write leaves a file of the old
  length, which is the safe direction.
- **Backends.** FAT: all of it. RAM disk: all of it (trivial). Firmware SFS:
  all of it while attached; the firmware's File protocol already has 64-bit
  `SetPosition`.
- **Ownership reaping.** A handle records the module that opened it, and
  closing a module closes its handles. `unofs/` already specifies this for the
  portable FAT12 core (PORT-SPEC 6.7).

Size: about 700 lines in `fat.c` and `pc64_fs.c`, ten `KX()` lines, and a host
test in the style of `unofs/unofs_test.c` run against a scratch FAT32 image.
Risk: medium. This is a new write path on real disks; it needs the existing
storage gates (`nvme_test.py`, `sdhci_test.py`) extended with a positional
write, a truncate, and a replace-while-open.

### 4.2 Long names and directory iteration (unofs)

**Today.** `fat.c` skips long-name entries (line 619), so every name is 8.3
and upper case. Listing buffers are `char[13]` in several places, and one
listing path holds at most 64 entries.

**Needed.** Mammoth can run on 8.3 names. A text editor that shows
`ACCESS~1.LOG` for `access.log.2026-11-27` is poor, and exFAT (4.3) has no
short names at all, so the handle API has to take long names from its first
day or change shape later.

**Who else gains.** Files, the browser's downloads, UnoCode (whose build step
upper-cases its extension tree to fit 8.3), unoxfer.

**Proposal.** The handle calls in 4.1 take UTF-8 paths of any component
length. Add an iterator that returns long names and 64-bit sizes:

```c
typedef struct { char name[256]; unsigned long long size;
                 unsigned char is_dir; unsigned mtime; } uno_dirent;
uno_dir *uno_fs_opendir(int vol, const char *path);
int      uno_fs_readdir(uno_dir *d, uno_dirent *out);     /* 1 = entry, 0 = end */
void     uno_fs_closedir(uno_dir *d);
```

Step one is reading long names (about 150 lines: assemble the entry run,
verify the checksum, fall back to the short name). Step two, creating them
(about 250 lines: short-alias generation, the entry run, the checksum), can
follow; until then a new file gets an 8.3 name as it does now. The existing
fixed-stride listing calls stay as they are and keep returning short names, so
no current caller changes.

### 4.3 Files over 4 GiB (unofs)

**Today.** FAT16 and FAT32 only. FAT32 cannot hold a file of 4 GiB or more.

**Needed.** Mammoth's reason for existing. Large files also arrive on sticks
formatted by other systems, which above 32 GB usually means exFAT or NTFS.

**Options.**

1. **exFAT, read then write.** A public specification, a simple structure
   (allocation bitmap, up-case table, directory entry sets, a no-FAT-chain
   flag for contiguous files that makes large reads fast). About 800 lines to
   read, 1200 more to write. This is the format a UnoDOS data volume would
   use.
2. **NTFS, read only.** Larger (about 2500 lines: MFT records, attribute
   lists, run lists, optional compression) and only ever read-only here.
   Useful for opening a file off a Windows disk; no help for saving.
3. **A native UnoDOS filesystem.** The most work by far, and nothing else can
   read it.

**Decided (arin, 2026-11-27): exFAT behind a build flag, plus NTFS read.**

- **exFAT**, read then write, compiled in by default and removed by a build
  flag for published images, the way `UNO_NOFW=1` removes the Intel firmware.
  Microsoft published the specification in 2019 and stated its patent position
  in terms of Linux and the OIN; whether that covers an independent OS is not
  settled here, and the flag keeps the question from blocking the engineering.
  The flag has to REMOVE, not merely skip, for the reason `build.sh` gives for
  `UNO_NOFW`: `build/esp` is populated incrementally.
- **NTFS, read only**, always on. It opens large files from Windows disks; a
  save goes to another volume.
- Order: exFAT read, NTFS read, exFAT write, then let the installer offer an
  exFAT data volume. All of it comes after the first Mammoth release
  (decision 4), which runs on FAT32 up to 4 GiB.

Related limits to lift in the same lane: `blkdev` skips NVMe namespaces with
4 KiB LBAs, and `fat.c` assumes 512-byte sectors.

### 4.4 Background work (unosched)

**Today.** pc64 runs one flow of control. No interrupts are used in normal
operation (the IDT exists for the debug harness's fault handlers and the
watchdog), drivers are polled, and `pc64_uui.c`'s frame loop calls each app's
`frame()` hook. Long work is hand-sliced into ticks (`uc_search_tick`,
`uc_lsp_tick`, the unoxfer job engine) or runs inline and freezes the desktop
until it ends. `unosched/` defines the portable concurrency contract
(CONTRACT-ARCH section 10) with two tiers: COOP, where locks compile to
nothing, and SMP over pthreads on the host.

**Needed.** The newline indexer must run while the UI stays live, and
`std::thread`, `std::mutex` and `std::atomic` must mean something.

**Options.**

1. **Cooperative tasks (fibers).** Each task has its own stack. The frame loop
   gives the scheduler a few milliseconds per frame. A task runs until it
   yields. Switches happen only at yield points, so no kernel code becomes
   re-entrant and nothing needs a lock that does not span a yield.
2. **Preemptive threads on a timer interrupt.** Every non-re-entrant structure
   in the kernel (heap, FAT cache, framebuffer, net stack) would need
   auditing and locking. Months of risk for no gain over option 1 on one core.
3. **SMP workers on the other cores.** Real parallelism, at the price of AP
   bring-up plus the same locking audit for anything a worker touches. The
   `uno_sync.h` API is already shaped for it. Option 1 does not close this
   door.

**Recommendation: option 1, as a third tier of unosched** between COOP and
SMP. Sketch:

```c
typedef struct uno_task uno_task;
uno_task *uno_task_spawn(void (*fn)(void *), void *arg,
                         unsigned stack_bytes, const char *name);
void uno_task_yield(void);            /* no-op on the main flow */
void uno_task_checkpoint(void);       /* yield only if the slice is spent */
void uno_task_sleep_ms(unsigned ms);
int  uno_task_done(const uno_task *t);
void uno_task_join(uno_task *t);      /* from main: runs the scheduler until done */
void uno_task_cancel(uno_task *t);    /* sets a flag the task polls */
void uno_sched_run(unsigned budget_ms);   /* ONE call in the frame loop */
```

Design points:

- **Where tasks yield without being asked.** Put `uno_task_checkpoint()` in
  the slow kernel loops a task is likely to sit in: the FAT read and write
  loops, block transfers, the net stack's waits. Straight-line code that reads
  a file then yields every few milliseconds with no change to the caller. The
  indexer needs nothing else: it calls `pread` once per chunk.
- **Locks become real in this tier.** A lock held across a yield (Mammoth
  holds its cache mutex around a read) must exclude the other flow.
  `uno_lock` in this tier is an owner field and a yield-wait loop. COOP ports
  keep the no-op; code written against `uno_sync.h` is correct on all three.
- **The context switch** is about 40 lines of assembly per architecture
  (x86-64 under the Microsoft ABI: `rbx rbp rdi rsi r12-r15`, `xmm6-xmm15`,
  MXCSR, the x87 control word; aarch64: `x19-x30`, `d8-d15`).
- **Stacks** come from the heap with a canary page pattern checked at each
  switch. A task that overruns is reported by name through `uno_debug`.
- **Reaping.** A task records its owning module; unloading a module cancels
  and joins its tasks.
- **Faults and the watchdog.** A task that never yields is the same hang as an
  app that never returns from `frame()`. The debug harness learns to name the
  current task in a crash record.

Size: about 600 lines including a host test built the way
`unosched/build.sh` already runs its COOP and SMP passes (same workload, same
answer on every tier). Risk: medium-low. The mechanism is small; the care goes
into the checkpoints, because a checkpoint inside a kernel function makes that
function re-entrant *from another task*. The rule to hold: a checkpoint may
only sit where the function's own shared state is consistent (between
clusters, not mid-update of a cached sector).

**Who else gains.** Any app with background work. Directly: the two bugs in
the project's own notes that were inline wait loops (the Wi-Fi join freeze and
the TCP wedge under a tight `net_poll()`), the installer's long copies, and
UnoCode's search.

### 4.5 A C++ runtime for modules (new subsystem: unocxx)

**Today.** Every `.UNO` module is freestanding C linked `-nostdlib`. Imports
are functions only, named in 23 characters or fewer, resolved against
`kExports`. Nothing runs static constructors. There is no `operator new`.

**Needed.** Section 2 item 3.

**Proposal.** A static library, `unocxx`, linked into each C++ module, and a
build step that produces such modules.

- **Toolchain.** `x86_64-w64-mingw32-g++` from the distribution package
  (`g++-mingw-w64-x86-64`), a new build dependency for pc64. On aarch64 the
  cosmo64 lane's llvm-mingw brings `clang++` and libc++; the runtime's own
  code is the same, its list of fill-ins differs.
- **Headers and flags.** Hosted C++ headers from the mingw sysroot, not
  `-ffreestanding`: libstdc++'s freestanding mode drops the containers.
  `-fno-exceptions`, RTTI on, `-mno-stack-arg-probe`.
- **Link.** Partial-link the app's objects with `libstdc++.a`, `libsupc++.a`
  and `libgcc.a`, then run the existing pipeline unchanged: `nm` for
  undefined symbols, the `kExports` check, thunks, DLL, `mkuno.py convert`.
  The standard library is linked statically into each module; mangled C++
  names never cross the module boundary, so the loader's 23-character
  function-only import rule stands as it is.
- **What unocxx supplies.**
  - `operator new` / `delete` over `malloc` / `free`.
  - An entry wrapper that walks the constructor list before the app's entry
    runs, and `__cxa_atexit` so destructors run at unload.
  - The 33 Win32 thread and lock names libstdc++ asks for, implemented over
    4.4. `std::thread` becomes a task, `std::mutex` a task-aware lock,
    `condition_variable` a wait queue. These are private to unocxx, not kernel
    exports: they are an implementation detail of one compiler's standard
    library.
  - The `std::__throw_*` family and the 5 unwinder names, all routed to the
    module-failure path in 4.10.
  - `std::chrono` clocks over the TSC and the RTC.
- **Rules for C++ on UnoDOS** (to go in `MODULES.md`): no exceptions, no
  iostreams, nothing that needs `std::locale` (so no `std::regex` and no
  string streams), no `thread_local`.
- **Gate.** A small C++ sample module in the SDK that exercises containers, a
  thread, a mutex and a static constructor, built and run by `gate.sh`. The
  runtime then breaks in the gate, not in Mammoth.

Size: about 900 lines plus the build function. Risk: medium. The unknowns are
the ones the spike could not reach: the COMDAT question in the partial link,
constructor-list layout in a `-nostdlib` DLL, and how much of libstdc++
arrives with each feature. All are found by building the sample module, which
is why that comes before Mammoth.

**Owner.** A new registry row. It touches two choke-points, both append-only:
`build.sh` (one new block) and nothing in `kExports` beyond 4.4 and 4.6.

### 4.6 libc surface (pc64_libc)

The kernel exports the float math family and a core of `string.h` and
`stdlib.h`. The spike wants more, and every one is ordinary C that other
modules would also use: `strtod`, `log` and the other double-precision math,
`wcslen`, `towlower`, `towupper`, `iswdigit` and friends, `isalnum` and the
rest of `ctype.h`, `strerror`, `gettimeofday`, `rand_s` over the TLS entropy
source.

**Recommendation.** Add these to `pc64_libc.c` and export them. Stubs that
exist only because a desktop library expects an OS (`getenv`, a `stderr`
stream) stay in unocxx. About 300 lines; the wide-character case tables are
the bulk. Low risk.

### 4.7 C++ exceptions

**What it would take.** On x86-64 this compiler unwinds through Windows
structured exception handling: `RtlLookupFunctionEntry` (the loader would have
to register each module's `.pdata`), `RtlVirtualUnwind` (an interpreter for
the x64 unwind codes), `RtlUnwindEx` and `RaiseException`. About 900 lines,
written from Microsoft's published format (the existing open implementations
are under licences this project does not take code from), and then again in
a different format for aarch64. The alternative, setjmp/longjmp exceptions,
needs a compiler and standard library built from source with a non-default
option, which is a heavier build dependency than a distribution package.

**Recommendation: do not build this now.** Compile C++ modules with
`-fno-exceptions`. A library-level throw (out of memory, an out-of-range
`at()`) becomes a module failure handled by 4.10. Mammoth's only `catch` is
around regex compilation, and 4.8 removes it. Revisit only if a later port
depends on exceptions for ordinary control flow.

### 4.8 Regular expressions

**Today.** UnoCode carries `uc_rx.c` (996 lines): a bytecode compiler and an
iterative backtracking matcher with a bounded backtrack stack and a step
budget. It supports greedy and lazy quantifiers, groups and named groups,
backreferences, all four lookarounds, inline case-insensitivity, and the
anchors `\A \z \G`. It drives UnoCode's grammars and its Find and Replace. It
is vendored from unocode-desktop and private to that module. unojs has no
`RegExp` at all (`unojs/UNOJS.md`: a `/re/` literal is a syntax error).

**Needed.** Mammoth uses `std::wregex` with ECMAScript syntax. That cannot
come along: it needs `std::locale` and exceptions.

**Decided (arin, 2026-11-27): promote UnoCode's engine to a shared service.**

1. **In Mammoth, upstream:** put regex behind a small interface in
   `core/search` (compile with an error string out; search a UTF-16 span with
   a previous-character-available flag). The desktop back end stays
   `std::wregex`. This is the one engine change the port needs, and it removes
   the `try`/`catch` that broke the spike build.
2. **In UnoDOS:** `uc_rx.c` becomes `unorx`, a subsystem of its own with no
   dependency on `unocode.h`, exported from the kernel as `uno_rx_compile`,
   `uno_rx_exec` and `uno_rx_free`. One engine in the OS: UnoCode, Mammoth,
   and later a `RegExp` for unojs all sit on it.

What the promotion has to settle:

- **Where the file lives.** It is canonical in unocode-desktop today. Either
  that repository takes it from UnoDOS (a direction flip for one file, the
  reverse of the 2026-08-21 flip for the rest of the editor) or the two copies
  are kept identical by the sync script. UnoCode's TextMate fidelity gate
  (UCD-28) must pass unchanged either way.
- **Budget exhaustion must be an error.** When the step budget runs out the
  engine reports "no match". For a grammar that is the right failure. For a
  search tool it is a silently missed result. `uno_rx_exec` needs a third
  outcome, and Mammoth shows it.
- **Text encoding.** The engine works on bytes. Mammoth's UnoDOS back end
  converts each line to UTF-8 and maps match offsets back.
- **Not yet verified:** non-ASCII case folding and `\u` escapes. Desktop
  Mammoth accepts both; check them before calling the syntax compatible.

Size: 300 to 400 lines. Risk: low; the engine's hard lessons are already in
it.

### 4.9 The heap

**Today.** `malloc` is first-fit over a 32 MB static array, shared by the
kernel and every app. Loaded modules live in a separate arena.

**Needed.** With its budgets turned down Mammoth fits in a few megabytes, so
this does not block the port. It does cap what the editor can do in memory
(sort and dedup budgets, undo depth), and the cap is shared with whatever else
is running.

**Proposal.** First step, small: size the arena from the memory map at boot
instead of a constant (the machine owns its memory map after detach), and
export `uno_mem_free_bytes()` so an app can size its budgets. About 150 lines.
A page allocator and per-app accounting are a separate project and are not
proposed here.

### 4.10 Recoverable module failure

**Today.** `abort()` in a production build is `for (;;) {}`. Any module that
calls it stops the machine.

**Needed.** With exceptions off, the standard library's response to a failed
allocation or a bad index is `abort`. An editor that takes the desktop down
with it on a failed 2 GB allocation is not acceptable, and the same is already
true of the C modules.

**Proposal.** `uno_mod_fail(const char *why)`: when called on behalf of a
module, log the reason, mark the app dead, and `longjmp` to a recovery point
the shell sets before it calls into any module hook (`build`, `action`, `key`,
`frame`, the canvas callbacks). The shell closes the window and reaps the
module's handles (4.1) and tasks (4.4). The module's heap blocks are leaked
unless allocations are tagged by owner, which 4.9's later work could add.
`abort()` from a module becomes this call; from the kernel it stays a panic.
About 200 lines across the loader, the shell's call sites and the debug
harness. Risk: medium, because the recovery point has to wrap every path into
a module, and one missed path is a jump through a stale frame.

### 4.11 Shell services

Two small things every document app needs and each currently builds for
itself, and one the first draft wrongly listed:

- **A file dialog.** The Office suite and UnoCode each have their own open
  and save pickers. A shared one (volume list, long names from 4.2, a filter,
  a name field for Save As), exported as `uno_ui_file_open` /
  `uno_ui_file_save`, about 400 lines in the toolkit lane.
- **The clipboard.** The only exported clipboard calls are
  `usc_ui_clipboard_get/set`, which belong to the scripting surface and its
  capability tiers. Apps need a plain pair, with a length (the current pair
  is NUL-terminated text).
- **Modifier state in the key hook: already solved.** (Corrected 2026-11-27
  while building step 1; the first draft of this plan listed it as a gap.)
  `UnoUuiApp.key(uni, scan, ctrl)` does not carry Shift or Alt, but the kernel
  exports `pc64_shell_key_mods()`, which a hook calls to read the full
  `UI_MOD_*` mask of the key it is handling. UnoOffice uses it. Nothing to
  build.

### 4.12 Not proposed

- **Printing.** UnoDOS has none; Mammoth's Linux and macOS front ends do not
  print either.
- **Input methods and wide font coverage.** Mammoth's interface exists in
  Japanese and Chinese. pc64's fonts and keyboard path would not serve them.
  The UnoDOS front end ships in the languages the system fonts can draw.
- **Language servers, plug-ins, AI commands, self-update.** Windows-only in
  Mammoth today, and each depends on process or network machinery this port
  does not need.

## 5. What stays in Mammoth

- `core/platform_unodos.cpp`: the `File` class and the `platform::` functions
  over 4.1. About 200 lines.
- The regex interface (4.8, part 1), upstream.
- The UnoDOS front end: one canvas in a unoui-class module, the same shape as
  UnoCode's. It implements `TextMeasure` over `uno_font_text_w_styled`, paints
  rows from `EditorView::layout()` with `uno_font_draw_mono`, and maps unoui
  events to `EditorView::key`, `typeText`, `hitTest` and the scroll calls.
  Around it: tabs, a status bar, find and replace, go to line, the encoding
  and wrap commands. The feature set matches the Linux and macOS front ends.
- **Vendoring.** The engine stays canonical in `hmofet/mammoth`. UnoDOS
  carries a generated copy under `pc64/mammoth/` with a sync script and a
  do-not-edit header, the arrangement UnoCode and Duum already use, and a
  registry row marked upstream.

## 6. Build order

Decided (arin, 2026-11-27): **one session, in order.** No parallel lanes.

1. **Tasks** (4.4): the unosched task tier, checkpoints in the slow kernel
   loops, the host oracle.
   **BUILT 2026-11-27, branch `unosched-tasks`, not yet landed.** What it is
   and how it is checked: `unosched/README.md` and `S-TSK` in `pc64/SPEC.md`
   on that branch. Where it differs from the sketch in 4.4:
   - **One kernel loop yields, not several: the FAT read.** A checkpoint in
     the whole-file write would pause with the allocation table half updated,
     so the write path waits for step 3's handle-based write, which can be
     designed around it. The net stack needed none: its calls already return
     at once, and a task simply yields between polls.
   - **A paused read fails if anything on the volume changed meanwhile**
     (`S-TSK-09`). Blunt on purpose; step 3's handles make it per-file. Until
     then a task that reads while something else writes must retry.
   - **The shell's idle wait runs tasks** (`pc64_tasks_idle_ms`), in addition
     to a 2 ms floor per frame. Driver delays do not: a task inside a
     driver's delay could re-enter the driver.
   - **Modal loops pause tasks.** They run their own loop and call neither
     hook. Adopting `pc64_tasks_idle_ms` in a modal loop is a one-line change
     per loop, left for when something needs it.
   - **No `uno_task_host` init.** The port's four functions are resolved at
     link time, so a task spawned before the first frame works.
   - **Conditions were added** (`uno_cond_*`), which 4.5's thread shim needs.
   - Step 2 should know: quickjs measures stack depth from a remembered base
     (`quickjs.c`, `__builtin_frame_address`), so it would misjudge its depth
     if ever run inside a task. Nothing does that today.
2. **C++ runtime** (4.5), with the libc additions (4.6) and the module
   failure path (4.10). Ends with the C++ sample module passing in `gate.sh`.
   **BUILT 2026-11-27.** `unocxx/README.md`, `pc64/uno_modfail.h`, `S-CXX`
   in `pc64/SPEC.md`. Where it differs from 4.5 and 4.10 above:
   - **Fewer Win32 names than the spike listed.** unocxx replaces libgcc's
     `gthr-win32*.o` and `emutls.o` members whole (threads, mutexes,
     conditions, once, keys, `thread_local` straight onto tasks), so most of
     the 33 never arise. `libgcc_eh.a` is not linked at all.
   - **The COMDAT question did not arise**: `ld -r` then a normal DLL link with
     section GC resolves everything. The one surprise was GC dropping the app
     descriptor; the build makes it a GC root.
   - **One guard, not one per call site.** The shell re-arms a single guard at
     the top of every frame-loop iteration, which covers every hook and every
     canvas callback. A failure inside a task ends the task and is queued for
     the next frame. The culprit is read off the caller's address, so the
     kernel's own `abort()` still panics.
   - **A failed unoui-class app's window becomes a notice** naming the
     reason; closing it and reopening loads a fresh copy (the old one's
     memory is not reclaimed).
   - **The libc additions also give `printf` its floats** (`%f %e %g`), which
     printed `<flt>` before.
3. **File handles** (4.1) and long-name reading (4.2), with the heap's first
   step (4.9).
   **BUILT 2026-11-27.** `pc64/STORAGE.md` "Files by handle", `S-FH` in
   `pc64/SPEC.md`, `pc64/tools/fat_host_test.sh`. Where it differs from 4.1,
   4.2 and 4.9 above:
   - **Handles on one file share one node** (size, chain, cluster map), keyed
     by the directory entry's position; that is what makes two handles agree
     and replace-while-open work.
   - **The orphan rule covers the old API too**: `uno_fs_write` over a file
     somebody has open no longer frees the chain under the reader.
   - **FSInfo is kept current.** `fsck.vfat` flagged its stale free count on
     every image this driver had written, before this step as well.
   - **The task rule is per file**, as promised: a paused handle read fails
     only if its own file shrank or the volume remounted.
   - **Volume kinds**: native FAT has everything; the RAM disk has read/write
     handles but no replace, remove or TEMP (it has no delete); firmware
     volumes are read-only. The NVMe and SDHCI gates were NOT extended: the
     host test grades the FAT logic against real images, and S-FH runs the
     same calls through the booted machine's block path.
   - **The heap** takes a quarter of the free conventional memory below 4 GiB,
     at most 512 MiB, at least 16 MiB, before the firmware goes (458 MiB on a
     2 GiB QEMU; none on the 256 MiB gate machine, which SKIPs S-FH-08). A BIOS
     boot keeps the fixed 32 MB.
4. **Mammoth** (section 5): the platform file, the front end, the vendoring.
   The regex promotion (4.8) and the shell services (4.11) ride with this
   step. **This is the first release: FAT32, files up to 4 GiB.**
   **BUILT 2026-11-27** (`pc64/MAMMOTH.md`, `S-RX` and `S-MAM` in
   `pc64/SPEC.md`). Where it differs from section 5 and 4.8 / 4.11:
   - **No vendored copy.** Mammoth's repository is private and has no
     licence, so a generated copy under `pc64/mammoth/` would publish it.
     `pc64/build.sh` builds `MAMMOTH.UNO` from a checkout named by
     `MAMMOTH_SRC` instead; the UnoDOS-specific files (`platform_unodos.cpp`,
     `regex_unodos.cpp`, the front end in `unodos/`) live in Mammoth's
     repository. Vendoring waits for the owner's decision.
   - **Mammoth's own checks run on the device**: `MAMTEST.UNO` runs the 667
     core and 1499 tools checks under SPECTEST (they needed the SPECTEST guest
     raised from 256 MB to 1 GB, and a task, because they take a minute).
   - **The regex promotion went through upstream**: unocode-desktop gave
     `uc_rx.c` a header of its own and `uc_rx_exec_ex` (three outcomes); the
     kernel compiles the vendored file once and `UNOCODE.UNO` imports it. The
     UnoCode sync that brought it also brought 20 upstream commits.
   - **Long-name WRITING came forward from step 5**: Mammoth's own tests (and
     anyone's file names) needed it. `fat.c` writes LFN runs with `NAME~N`
     aliases, graded by mtools and fsck.
   - **unocxx learned two things from a real program**: an allocation is a
     yield point for a task whose slice is spent (C++ computes without
     yielding), and crash reports now name module addresses
     (`MAMTEST.UNO+0x258f9`).
   - **Not verified**: non-ASCII case folding in regex (the engine folds
     ASCII; documented as a limit), the NVMe and SDHCI paths for the big
     file (QEMU's default AHCI disk only).
5. **exFAT read**, **NTFS read**, **exFAT write** (4.3), then long-name
   writing (4.2). No Mammoth changes are expected: the engine and the handle
   API are 64-bit from the start. (Long-name writing landed with step 4.)
   **BUILT 2026-11-27.** `pc64/STORAGE.md` "exFAT and NTFS". exFAT read and
   write in one go (`exfat.c`), NTFS read (`ntfs.c`), both behind the handle
   API through `pc64_fs.c`'s operations tables. As decided: exFAT compiled in
   by default and out with `UNO_EXFAT=0`, which `tools/mkrelease.sh` now
   requires of a published image; NTFS always on. Checked on the host against
   images made and read back by other implementations (including a file at
   4.5 GiB on exFAT and a sparse 5 GiB one on NTFS), and in SPECTEST on
   attached exFAT and NTFS disks. Not done: TexFAT, NTFS compression, the
   installer offering an exFAT data volume (no change asked of it yet).

Each step lands on `master` with its own gate before the next begins, so
`master` stays green and every step is useful on its own. Steps 1 to 3 are not
"for Mammoth" in the tree.

Per AGENTS.md the lanes still apply even with one session: steps 3 and 5 are
changes in the unofs lane, step 1 extends unosched, step 2 is a new registry
row (unocxx), 4.10 touches the app registry and debug harness lanes, 4.11 is
the toolkits lane, and `unorx` is a new row. One commit stays one lane.

## 7. Decisions (arin, 2026-11-27)

1. **A C++ compiler becomes a pc64 build dependency: yes, with an opt-out.**
   C++ modules build by default; a flag in the style of `UNO_STUDIO=0` skips
   them so the OS still builds on a machine without `g++`. The kernel stays C.
2. **Files of 4 GiB and above: exFAT behind a build flag, plus NTFS read**
   (4.3).
3. **Regex: promote UnoCode's engine** to a shared service (4.8).
4. **First release: ship on FAT32 at up to 4 GiB.** Larger files arrive when
   step 5 lands.
5. **Staging: one session, in order** (section 6).

## 8. Verification, per phase

- **A:** host test against a scratch FAT32 image (create, positional write
  past the end, truncate, replace while a reader holds the old file, long-name
  listing), checked with `fsck.vfat` and `mtools`; then the existing NVMe and
  SDHCI QEMU gates with a positional write added.
- **B:** the unosched host oracle extended to the task tier; a QEMU test where
  a task copies a large file while the harness measures frame times.
- **C:** the C++ sample module in `gate.sh`.
- **D:** Mammoth's own engine checks (655 core, 1499 tools) built for pc64 and
  run inside the module under QEMU, plus a scripted open, edit, save and
  byte-compare of a multi-gigabyte file pulled back out of the disk image.
- **E:** host tests against images made by `mkfs.exfat`, read back with
  `exfatprogs`' `fsck.exfat`.

## Appendix: unresolved symbols from the spike

Win32, threads and locks (33): `CloseHandle CreateThread DeleteCriticalSection
DuplicateHandle EnterCriticalSection ExitThread FormatMessageA FreeLibrary
GetCurrentProcess GetCurrentThread GetCurrentThreadId GetExitCodeThread
GetLastError GetModuleHandleExW GetSystemInfo GetSystemTimeAsFileTime
GetThreadId InitializeConditionVariable InitializeCriticalSection
LeaveCriticalSection LocalFree ResumeThread SetLastError Sleep
SleepConditionVariableCS TlsAlloc TlsFree TlsGetValue TlsSetValue
TryEnterCriticalSection WaitForSingleObject WakeAllConditionVariable
WakeConditionVariable`

Unwinder (5): `RaiseException RtlCaptureContext RtlLookupFunctionEntry
RtlUnwindEx RtlVirtualUnwind`

C library and startup (39): `__acrt_iob_func _errno isalnum rand_s _CRT_MT
__mingw_strtod __mingw_vsnprintf __mingw_vsprintf __mingwthr_key_dtor
_pei386_runtime_relocator abort atexit calloc fputc fputs free fwrite getenv
gettimeofday iswdigit log malloc memchr memcmp memcpy memmove memset read
realloc sleep strchr strcmp strerror strlen strncmp strtoul towlower usleep
wcslen`

Mammoth's own, expected (the platform layer and `search.cpp`, which did not
compile): `platform::openFile createTempFile replaceFile lastErrorString`,
`isWordChar foldCase unescape`, `LineReader::fill/next`,
`Searcher::matchesInText`.
