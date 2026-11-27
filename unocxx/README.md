# unocxx: C++ for `.UNO` modules

UnoDOS's kernel is C, and so was every module until 2026-11-27. unocxx lets a
module be written in C++17 with the standard library: containers, strings,
`shared_ptr`, `std::function`, RTTI, `std::thread`, `std::mutex`,
`condition_variable`, `thread_local`, `std::chrono`, `<random>`. It exists so
that the next C++ program brought to UnoDOS is a port, not a rewrite. The
first is the Mammoth text editor (`docs/MAMMOTH-PORT-PLAN.md`).

## What a C++ module is

The same `.UNO` as a C module (`pc64/MODULES.md`): a flattened PE32+ DLL whose
imports are kernel functions reached through thunks. The difference is what is
linked INTO it:

```
app.cpp ... --> app objects
                 + unocxx (cxx_os.c, cxx_rt.cpp)
                 + libstdc++.a libsupc++.a libgcc.a    ld -r: only the members used
             --> one relocatable object; what is still undefined is plain C
             --> tools/mkcxx.py: every name must be a kernel export
             --> thunks, DLL (section GC), mkuno.py convert --> APPS\NAME.UNO
```

The standard library is linked statically into each module. Mangled C++ names
never cross the module boundary, so the loader's rule (imports are C functions,
23 characters at most) holds unchanged. A module of a few hundred lines with
threads and containers comes out around 200 KB.

Build one with the `cxx_module` function in `pc64/build.sh`:

```sh
cxx_module myapp build/esp/APPS/MYAPP.UNO 1 apps/myapp.cpp apps/other.cpp
```

The third argument is the header flags (1 = unoui-class). `.c` sources in the
list are compiled as C with the kernel's module flags.

## The rules

- **No exceptions.** Modules are built `-fno-exceptions`. Write code that does
  not throw; a library that would throw instead fails the module (below).
- **No iostreams, no `std::locale`**, so no `std::regex` and no string streams.
  Regular expressions come from the kernel's regex service.
- **`thread_local` works** (emulated, per task) but costs a lookup per access.
- **A `std::thread` is a task** (`unosched/README.md`): one processor, no
  preemption. A thread runs until it yields, and every blocking standard
  library call (a contended `lock`, a `wait`, `join`, `sleep_for`,
  `this_thread::yield`) yields. A loop that never yields freezes the desktop.
  Call `std::this_thread::yield()` in long loops.
- **`hardware_concurrency()` is 1**, and that is the truth.
- **Nothing modal from a thread.** Same rule as any task.
- **Static constructors run before your entry returns**, in link order, last
  first (MinGW's order). Static destructors are registered but not run: the
  shell does not unload a resident module.

## When a C++ module fails

`-fno-exceptions` does not stop the prebuilt library from throwing: a
`vector` that cannot grow calls `std::__throw_length_error`, `at()` past the
end calls `std::__throw_out_of_range_fmt`. unocxx replaces that whole family,
and `operator new`, with calls to `uno_mod_fail(why)` (`pc64/uno_modfail.h`).
A throw from anywhere else in the library reaches the unwinder, which a module
does not have; its entry points are stubs that fail the module naming the
exception's type. `abort()` in a module is the same call.

The shell then closes the module's windows and kills its tasks, and a
unoui-class app's window comes back as a notice saying why. The machine keeps
running. The module's heap blocks are not reclaimed until reboot.

## What is in this directory

| File | What it answers |
|---|---|
| `cxx_os.c` | Threads, mutexes, conditions, once, TLS keys, `thread_local` (libgcc's `gthr-win32*.o` and `emutls.o`, replaced whole), the Win32 and C runtime names the rest of libstdc++ calls, stdio to the system log, the entry wrapper that runs static constructors |
| `cxx_rt.cpp` | `operator new`/`delete` (all forms), the `std::__throw_*` family (libstdc++'s `functexcept.o`, replaced whole), the unwinder stubs |

Each replaces WHOLE archive members on purpose: define only some of a member's
names and the linker pulls the member for the rest, and the two copies
collide.

`tools/mkcxx.py` is the import step. MinGW's headers declare part of the C
runtime `__declspec(dllimport)`, so some calls load through `__imp_X` cells;
mkcxx writes those cells and checks that every remaining name is in the
kernel's export table.

## The toolchain

`x86_64-w64-mingw32-g++` (Debian/Ubuntu `g++-mingw-w64-x86-64`, the win32
thread model, GCC 13 at the time of writing), the same compiler family pc64 is
built with. It is a build dependency; `UNO_CXX=0 ./build.sh` builds the OS
without any C++ module. The names unocxx supplies are what THIS compiler's
standard library asks for. A different compiler (llvm-mingw's libc++ on
aarch64, for cosmo64) brings a different list; the runtime's own logic carries
over, its list of fill-ins does not.

## How it is checked

`APPS\CXXDEMO.UNO` (`pc64/apps/cxxdemo.cpp`) runs 15 runtime checks when its
window is built and has four keys that make it fail on purpose. SPECTEST's
`S-CXX` suite (`pc64/SPEC.md`) builds that window, reads the verdict and
drives the four failures, in every gate run.
