/* uno_task - cooperative tasks: the COOP scheduler tier with real stacks
 * (CONTRACT-ARCH 10A, "round-robin; switch at yield/event-wait").
 *
 * A task is a function running on its own stack. It runs until it yields; the
 * main flow (the one the machine booted on) gives the scheduler time by
 * calling uno_sched_run(). There is no preemption and no second core, so:
 *
 *   - code between two yield points is atomic, exactly as on the COOP floor;
 *   - a lock is only needed for state held ACROSS a yield, and uno_sync.h's
 *     uno_lock is real in this tier for that reason;
 *   - nothing in the kernel becomes re-entrant except where it yields on
 *     purpose (uno_task_checkpoint), and each such place has to be consistent
 *     at that line.
 *
 * WHY IT EXISTS. Long work on this OS was either hand-sliced into a tick
 * function or ran inline and froze the desktop. A task lets it be written as
 * straight-line code: read, compute, yield now and then.
 *
 * WHAT A PORT SUPPLIES (the mechanism half). Four functions, resolved at link
 * time so that nothing needs initialising and a spawn before the first frame
 * works:
 *
 *   void *uno_task_plat_alloc(unsigned long bytes);
 *   void  uno_task_plat_free(void *p);
 *   unsigned long long uno_task_plat_now_us(void);   monotonic; 0 = no clock
 *   void  uno_task_plat_fault(const char *task, const char *why);
 *
 * and uno_task.c carries the context switch for x86-64 (both calling
 * conventions) and aarch64. With no clock, time slices are counted instead of
 * measured and a sleep is a single yield.
 *
 * OWNERSHIP. Every spawned task is ended by exactly one of: uno_task_join
 * (wait, then free), uno_task_detach (frees itself when it returns), or
 * uno_task_kill (forced). The handle is dead after any of them.
 */
#ifndef UNO_TASK_H
#define UNO_TASK_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct uno_task uno_task;
typedef void (*uno_task_fn)(void *arg);

#define UNO_TASK_MAX        64              /* live tasks, system-wide       */
#define UNO_TASK_STACK_MIN  (16ul * 1024)
#define UNO_TASK_STACK_DEF  (64ul * 1024)   /* what stack_bytes = 0 means    */

/* ---- lifecycle ----------------------------------------------------------- */
/* 0 if the table is full or the stack cannot be allocated. `name` is copied
 * (15 characters) and is what a fault report and the task list show. */
uno_task *uno_task_spawn(uno_task_fn fn, void *arg, unsigned long stack_bytes,
                         const char *name);
int  uno_task_done(const uno_task *t);      /* returned, killed or faulted   */
void uno_task_join(uno_task *t);            /* wait for it, then free it     */
void uno_task_detach(uno_task *t);          /* it frees itself on return     */
void uno_task_cancel(uno_task *t);          /* ask; the task polls           */
void uno_task_kill(uno_task *t);            /* forced: drops its stack where
                                               it stands. Locks it held are
                                               taken over by the next waiter,
                                               with a fault report.          */
/* Kill every task whose entry function lies in [lo, hi): what a module loader
 * calls before it unmaps a module. Returns how many. */
int  uno_task_kill_range(const void *lo, const void *hi);

/* ---- inside a task ------------------------------------------------------- */
uno_task *uno_task_self(void);              /* 0 on the main flow            */
const char *uno_task_name(const uno_task *t);   /* "main" for 0              */
int  uno_task_cancelled(void);              /* has someone asked me to stop? */
void uno_task_exit(void);                   /* return from here; no-op on main */
/* Give the processor away. In a task: back to the scheduler. On the main flow:
 * every runnable task gets one slice, which is what lets main wait for one. */
void uno_task_yield(void);
/* Yield only if this task has used up its slice. Free on the main flow. This
 * is the call that goes inside slow kernel loops. */
void uno_task_checkpoint(void);
void uno_task_sleep_ms(unsigned ms);

/* ---- the scheduler ------------------------------------------------------- */
/* Run tasks for up to budget_us microseconds (0 = one pass), from the main
 * flow only. Returns as soon as nothing can make progress. The return value is
 * the number of tasks still alive. Costs one load and a branch when there are
 * none, so it can sit in a frame loop unconditionally. */
int  uno_sched_run(unsigned long budget_us);
void uno_sched_set_slice_us(unsigned long us);     /* default 2000          */
int  uno_task_count(void);                         /* alive                 */
int  uno_task_runnable(void);                      /* ready to run right now */

typedef struct {
    const char   *name;
    int           state;            /* UNO_TS_*                              */
    unsigned long stack_bytes, stack_used;   /* high-water mark              */
    unsigned long long run_us;      /* 0 with no clock                       */
    unsigned long switches;
} uno_task_info;
enum { UNO_TS_READY = 1, UNO_TS_SLEEP, UNO_TS_DONE, UNO_TS_FAULT };
/* the i-th live task, i in [0, UNO_TASK_MAX); 0 if that slot is empty */
int  uno_task_stat(int i, uno_task_info *out);

/* ---- sync (what uno_sync.h maps onto in this tier) ------------------------ */
typedef struct { void *owner; } uno_task_mutex;     /* zero-initialised = free */
typedef struct { unsigned long seq; } uno_task_cond;

void uno_task_lock(uno_task_mutex *m);      /* not recursive                 */
int  uno_task_trylock(uno_task_mutex *m);   /* 1 = taken                     */
void uno_task_unlock(uno_task_mutex *m);
/* Release m, wait for a signal, take m again. Wakeups may be spurious: wait in
 * a loop on the condition itself. */
void uno_task_cond_wait(uno_task_cond *c, uno_task_mutex *m);
/* 1 = signalled, 0 = timed out (with no clock: after one pass) */
int  uno_task_cond_wait_ms(uno_task_cond *c, uno_task_mutex *m, unsigned ms);
void uno_task_cond_signal(uno_task_cond *c);        /* wakes every waiter    */

#ifdef __cplusplus
}
#endif
#endif /* UNO_TASK_H */
