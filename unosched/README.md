# unosched, tiered concurrency: the COOP floor + sync/job API (Phase 7, §10)

One portable API (`uno_sync.h`), tiered backends chosen at compile time:

- **COOP floor** (default), no preemption, so `uno_lock/unlock` compile to nothing
  and `uno_parallel_for` runs inline/serial. Zero cost on tiny ports.
- **SMP** (`-DUNO_SMP`), `pthreads`: real mutex; `uno_parallel_for` fans out across
  cores.
- **COOP with tasks** (`-DUNO_TASKS`, `uno_task.h`): still one processor and no
  preemption, but a task has its own stack and can yield in the middle of a
  critical section, so `uno_lock` is real. See below.

App/kernel code uses the same calls everywhere; they vanish on a 6502 and become
real atomics/mutexes on a Saturn/PS3/host.

## Tasks (`uno_task.h`, `uno_task.c`)

A task is a function on its own stack. It runs until it yields; the main flow
gives the scheduler time with `uno_sched_run(budget_us)`. This is the contract's
COOP scheduler tier (CONTRACT-ARCH 10A, "round-robin; switch at yield") with the
one mechanism it needs, `ctx_switch`, written for x86-64 under both calling
conventions and for aarch64.

What it is for: work that takes longer than a frame. Without tasks that work is
either cut by hand into a tick function or it runs inline and the desktop
freezes until it returns. With them it is straight-line code:

```c
static void index_file(void *arg)
{
    while (more && !uno_task_cancelled()) {
        read_a_chunk();             /* the FAT read loop yields by itself     */
        count_newlines();
        uno_task_checkpoint();      /* yields only if the 2 ms slice is spent */
    }
}
...
t = uno_task_spawn(index_file, doc, 0, "index");    /* from an app, any time  */
...
if (uno_task_done(t)) { uno_task_join(t); show_result(); }   /* its frame hook */
```

The rules that follow from "one processor, no preemption":

- **Between two yields a task is atomic.** Nothing else runs. Shared state that
  is consistent at every yield point needs no lock.
- **A lock is for state held across a yield.** `uno_lock` never spins: a waiter
  gives the processor away, and on the main flow waiting runs the tasks.
- **Nothing becomes re-entrant except where it yields on purpose.** A kernel loop
  that calls `uno_task_checkpoint()` has to be consistent at that line, because
  another flow may enter the same function while this one is away. On pc64 one
  loop does: the FAT read.
- **A task must not block the machine.** A loop with no yield in it is the same
  hang as an app that never returns from its frame hook.
- **End every task exactly once**: `uno_task_join`, `uno_task_detach` or
  `uno_task_kill`.

A port supplies four functions (memory, a monotonic clock, a fault report),
resolved at link time, and calls `uno_sched_run` from its main loop. With no
clock, slices are counted in checkpoints and a sleep is one yield. pc64's half
is `pc64/pc64_tasks.c`; its contracts are `S-TSK` in `pc64/SPEC.md`.

What it deliberately is not: preemptive (the PREEMPT tier), or parallel (the SMP
tier). Code written against `uno_sync.h` with tasks is already correct on both.

## Host SMP + ThreadSanitizer oracle (the §10 correctness contract)

`sh unosched/build.sh` runs the **concurrency stress pass**: the SAME workload built
three ways and checked -

- **COOP** result `== ` **SMP** result `== ` expected (order-independent sum),
- the **guarded** SMP build is **TSan-clean**,
- a **`-DUNO_RACE`** build with the mutex removed is **caught by TSan** ("data race")
, discrimination, so the clean pass isn't vacuous.

This is the cheap, deterministic oracle for Saturn/PS3 parallel correctness *before*
that hardware (Phase 10), exactly as the software rasteriser is the oracle for the
GPU backends. Note: TSan needs ASLR disabled on this kernel, `build.sh` runs the
instrumented binaries under `setarch -R`.

## The task tier's oracle

The same script then builds `uno_task_test.c` once per calling convention the
machine can execute, because the context switch is the part that cannot be
argued correct and there is one per convention:

| Variant | What it runs | Needs |
|---|---|---|
| native, `-O2` and `-O0` | the host's own convention | the host compiler |
| mingw, under wine | Microsoft x64: the object code pc64 links | `x86_64-w64-mingw32-gcc`, `wine` |
| aarch64, under qemu-user | AAPCS64 | `aarch64-linux-gnu-gcc`, `qemu-aarch64` |

A variant whose tools are missing is skipped, and says so. A caller that must
not lose one lists it in `UNO_TASK_REQUIRE`; pc64's `tools/gate.sh` requires
`mingw`.

Time in the test is virtual (a counter the test advances), so every slice,
sleep and budget is exact on all three. A `-DUNO_RACE` build takes the lock out
of a read-yield-write loop and must lose updates, every run.

The test has been checked against deliberate damage to `uno_task.c`: dropping
the restore of any one callee-saved register, of MXCSR, FPCR or the x87 control
word, the stack canary check, or the lock's wait each fails it. Repeat that
after changing a context switch; a switch that loses one register can pass a
weaker test for a long time.
