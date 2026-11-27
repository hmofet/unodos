/* uno_task_test - the host oracle for the task tier (CONTRACT-ARCH 10, 15.2).
 *
 * Built and run three ways by build.sh, because the part of uno_task.c that
 * cannot be reasoned into correctness is the context switch and there is one
 * per calling convention:
 *
 *   native            System V x86-64 (or whatever the host is)
 *   mingw, under wine Microsoft x64 - the SAME object code pc64 links
 *   aarch64, under qemu-user
 *
 * Time is virtual: uno_task_plat_now_us() returns a counter that moves one
 * microsecond per read and by burn() when a task "works", so every slice,
 * sleep and budget below is exact and repeatable on all three.
 *
 * -DUNO_RACE removes the lock from the lost-update test. That build must FAIL
 * that one check, which is what shows the passing build is not vacuous.
 */
#define UNO_TASKS
#include "uno_sync.h"
#include "uno_task.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fenv.h>

/* ---- the platform half ---------------------------------------------------- */
static unsigned long long g_now = 1000;
static int   g_noclock;
static long  g_allocs, g_frees;
static unsigned char *g_last_blk;
static int   g_faults;
static char  g_fault_task[32], g_fault_why[96];

void *uno_task_plat_alloc(unsigned long n)
{ g_allocs++; g_last_blk = (unsigned char *)malloc(n); return g_last_blk; }
void uno_task_plat_free(void *p) { g_frees++; free(p); }
unsigned long long uno_task_plat_now_us(void) { return g_noclock ? 0 : ++g_now; }
void uno_task_plat_fault(const char *task, const char *why)
{
    g_faults++;
    snprintf(g_fault_task, sizeof g_fault_task, "%s", task);
    snprintf(g_fault_why, sizeof g_fault_why, "%s", why);
}
static void burn(unsigned long us) { g_now += us; }

/* ---- bookkeeping ---------------------------------------------------------- */
static int g_checks, g_failed;
#define CHECK(cond, ...) do { g_checks++; if (!(cond)) { g_failed++; \
    printf("  FAIL %s:%d  ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static char g_log[4096];
static void logc(char c) { size_t n = strlen(g_log); if (n < sizeof g_log - 1) { g_log[n] = c; g_log[n + 1] = 0; } }
static void drain(void) { int guard = 0; while (uno_sched_run(0) > 0 && ++guard < 1000000) { } }

/* ---- 1: tasks run, interleave in order, and finish ------------------------ */
static void t_abc(void *a) { int i; for (i = 0; i < 3; i++) { logc(*(char *)a); uno_task_yield(); } }
static void test_basic(void)
{
    char a = 'a', b = 'b', c = 'c';
    uno_task *ta, *tb, *tc;
    g_log[0] = 0;
    CHECK(uno_task_self() == 0, "main is not a task");
    CHECK(strcmp(uno_task_name(0), "main") == 0, "main's name");
    ta = uno_task_spawn(t_abc, &a, 0, "a");
    tb = uno_task_spawn(t_abc, &b, 0, "b");
    tc = uno_task_spawn(t_abc, &c, 0, "c");
    CHECK(ta && tb && tc, "spawn");
    CHECK(uno_task_count() == 3, "count=%d", uno_task_count());
    CHECK(g_log[0] == 0, "a task ran before the scheduler did");
    drain();
    CHECK(strcmp(g_log, "abcabcabc") == 0, "order was %s", g_log);
    CHECK(uno_task_done(ta) && uno_task_done(tb) && uno_task_done(tc), "done");
    uno_task_join(ta); uno_task_join(tb); uno_task_join(tc);
    CHECK(uno_task_count() == 0, "count after join");
    CHECK(g_allocs == g_frees, "leak: %ld allocs, %ld frees", g_allocs, g_frees);
}

/* ---- 2: registers survive a switch ---------------------------------------- */
/* Many live integer and floating values across every yield, so the compiler
 * has to keep some in callee-saved registers (and xmm6+ on Windows). Two
 * instances interleave; each must match the same loop run straight through. */
typedef struct { unsigned long long seed; int yields; unsigned long long isum; double fsum; } mixarg;
static void mix(mixarg *m)
{
    unsigned long long a = m->seed, b = a * 3 + 1, c = a ^ 0x9E3779B97F4A7C15ull,
                       d = a + 7, e = ~a, f = a << 3, g = a | 5, h = a * 11;
    double p = (double)(m->seed % 97) + 0.5, q = p * 1.25, r = p - 3.0, s = q * r,
           u = p / 7.0, v = q + 11.0, w = r * 0.5, x = s - u, y = v * 1.0001, z = w + x;
    int i;
    for (i = 0; i < 200; i++) {
        a += b ^ (c >> 3); b = b * 5 + d; c ^= e + f; d += g; e = e * 7 + h;
        f ^= a; g += b >> 7; h = h * 3 + c;
        p = p * 1.000001 + q * 1e-7; q += r * 1e-6; r = r * 0.999999 + s * 1e-9;
        s += u; u = u * 1.0000001 + v * 1e-8; v += w * 1e-6; w += x * 1e-7;
        x = x * 0.9999999 + y * 1e-9; y += z * 1e-8; z += p * 1e-9;
        if (m->yields) uno_task_yield();
    }
    m->isum = a ^ b ^ c ^ d ^ e ^ f ^ g ^ h;
    m->fsum = p + q + r + s + u + v + w + x + y + z;
}
static void t_mix(void *a) { mix((mixarg *)a); }
static void test_registers(void)
{
    mixarg ref1 = { 12345, 0, 0, 0 }, ref2 = { 987654321, 0, 0, 0 };
    mixarg m1 = { 12345, 1, 0, 0 }, m2 = { 987654321, 1, 0, 0 };
    double keep = 3.25; unsigned long long ikeep = 0xABCDEF0123456789ull;
    uno_task *t1, *t2;
    int i;
    mix(&ref1); mix(&ref2);
    t1 = uno_task_spawn(t_mix, &m1, 0, "mix1");
    t2 = uno_task_spawn(t_mix, &m2, 0, "mix2");
    /* main keeps values of its own live across the switches too */
    for (i = 0; i < 500 && uno_sched_run(0) > 0; i++) { keep = keep * 1.0000001 + 1e-9; ikeep = ikeep * 3 + (unsigned)i; }
    CHECK(m1.isum == ref1.isum && m2.isum == ref2.isum, "integer state corrupted across a switch");
    CHECK(m1.fsum == ref1.fsum && m2.fsum == ref2.fsum, "floating state corrupted across a switch");
    CHECK(keep > 3.25 && keep < 3.26 && ikeep != 0, "main's own values");
    uno_task_join(t1); uno_task_join(t2);
}

/* ---- 3: the floating-point control words belong to the task --------------- */
/* Two separate things are checked, because x86 has two control words and a
 * switch that restored only one of them passed an earlier version of this
 * test: the MODE a task reads back (the x87 word, on x86), and the mode
 * arithmetic actually ROUNDS in (MXCSR there, FPCR on ARM). */
static int g_fe_seen;
static double g_fe_div;
static double third(void) { volatile double one = 1.0, three = 3.0; return one / three; }
static void t_fenv(void *a)
{
    (void)a;
    fesetround(FE_UPWARD);
    uno_task_yield();
    g_fe_seen = fegetround();
    g_fe_div = third();
    fesetround(FE_TONEAREST);
}
static void test_fenv(void)
{
    uno_task *t;
    double near_ref, up_ref;
    fesetround(FE_UPWARD);    up_ref = third();
    fesetround(FE_TONEAREST); near_ref = third();
    CHECK(up_ref != near_ref, "this host does not round 1/3 differently upward");
    t = uno_task_spawn(t_fenv, 0, 0, "fenv");
    uno_sched_run(0);
    CHECK(fegetround() == FE_TONEAREST, "a task's rounding mode leaked into main");
    CHECK(third() == near_ref, "a task's rounding leaked into main's arithmetic");
    drain();
    CHECK(g_fe_seen == FE_UPWARD, "the task lost its rounding mode across a switch");
    CHECK(g_fe_div == up_ref, "the task's arithmetic stopped rounding upward after a switch");
    uno_task_join(t);
}

/* ---- 4: a lock held across a yield excludes ------------------------------- */
static long g_shared;
static uno_mutex_t g_lk = UNO_MUTEX_INIT;
static void t_rmw(void *a)
{
    int i; (void)a;
    for (i = 0; i < 100; i++) {
#ifndef UNO_RACE
        uno_lock(&g_lk);
#endif
        { long v = g_shared; uno_task_yield(); g_shared = v + 1; }
#ifndef UNO_RACE
        uno_unlock(&g_lk);
#endif
        uno_task_yield();
    }
}
static void test_lock(void)
{
    uno_task *t[8]; int i;
    (void)&g_lk;                        /* referenced even in the UNO_RACE build */
    g_shared = 0;
    for (i = 0; i < 8; i++) t[i] = uno_task_spawn(t_rmw, 0, 0, "rmw");
    drain();
    printf("lost-update sum=%ld expected=800\n", g_shared);
    CHECK(g_shared == 800, "LOST UPDATE: %ld of 800", g_shared);
    for (i = 0; i < 8; i++) uno_task_join(t[i]);
}

/* ---- 5: sleep wakes in time order ----------------------------------------- */
static void t_sleep(void *a) { unsigned ms = (unsigned)(size_t)a; uno_task_sleep_ms(ms); logc((char)('0' + ms / 10)); }
static void test_sleep(void)
{
    uno_task *a, *b, *c; unsigned long long t0;
    g_log[0] = 0;
    a = uno_task_spawn(t_sleep, (void *)(size_t)30, 0, "s30");
    b = uno_task_spawn(t_sleep, (void *)(size_t)10, 0, "s10");
    c = uno_task_spawn(t_sleep, (void *)(size_t)20, 0, "s20");
    uno_sched_run(0);
    CHECK(g_log[0] == 0, "a sleeper woke at once");
    CHECK(uno_task_runnable() == 0, "sleepers counted as runnable");
    t0 = g_now;
    while (uno_task_count() > 0 && g_now - t0 < 100000) { burn(1000); uno_sched_run(0); }
    CHECK(strcmp(g_log, "123") == 0, "wake order was %s", g_log);
    CHECK(g_now - t0 >= 30000 && g_now - t0 < 40000, "took %llu us", g_now - t0);
    uno_task_join(a); uno_task_join(b); uno_task_join(c);
    /* a sleep on the main flow keeps the tasks moving */
    g_log[0] = 0;
    a = uno_task_spawn(t_sleep, (void *)(size_t)10, 0, "s10");
    uno_task_sleep_ms(20);
    CHECK(strcmp(g_log, "1") == 0, "main's sleep starved the tasks");
    uno_task_join(a);
}

/* ---- 6: checkpoint yields on the slice, and only in a task ----------------- */
static void t_slices(void *a)
{
    int i; (void)a;
    for (i = 0; i < 400; i++) { burn(100); uno_task_checkpoint(); }
}
static void test_checkpoint(void)
{
    uno_task *t; uno_task_info in; int i, found = 0;
    unsigned long long before = g_now;
    uno_task_checkpoint();
    CHECK(g_now == before, "checkpoint on main read the clock");
    uno_sched_set_slice_us(2000);
    t = uno_task_spawn(t_slices, 0, 0, "slices");
    drain();
    for (i = 0; i < UNO_TASK_MAX; i++)
        if (uno_task_stat(i, &in) && strcmp(in.name, "slices") == 0) { found = 1; break; }
    /* 400 x 100 us = 40 ms of work in 2 ms slices: 20 slices, give or take */
    CHECK(found && in.switches >= 19 && in.switches <= 22, "switches=%lu", found ? in.switches : 0ul);
    CHECK(found && in.run_us >= 40000 && in.run_us < 42000, "run_us=%llu", found ? in.run_us : 0ull);
    CHECK(found && in.stack_used > 0 && in.stack_used < in.stack_bytes, "stack_used=%lu", found ? in.stack_used : 0ul);
    uno_task_join(t);
}

/* ---- 7: the budget is honoured and the turn rotates ----------------------- */
static long g_work[3];
static void t_spin(void *a)
{
    long *w = (long *)a;
    while (!uno_task_cancelled()) { burn(100); (*w)++; uno_task_checkpoint(); }
}
static void test_budget(void)
{
    uno_task *t[3]; int i; unsigned long long t0;
    uno_sched_set_slice_us(1000);
    for (i = 0; i < 3; i++) { g_work[i] = 0; t[i] = uno_task_spawn(t_spin, &g_work[i], 0, "spin"); }
    t0 = g_now;
    CHECK(uno_sched_run(5000) == 3, "all three still alive");
    CHECK(g_now - t0 >= 5000 && g_now - t0 < 6500, "a 5 ms budget ran for %llu us", g_now - t0);
    for (i = 0; i < 20; i++) uno_sched_run(5000);
    /* 21 runs x 5 slices cut mid-pass: the starting point must rotate, or the
     * first task gets two slices a run and the last one gets one */
    CHECK(g_work[0] > 300 && g_work[1] > 300 && g_work[2] > 300 &&
          labs(g_work[0] - g_work[2]) < 40, "unfair: %ld %ld %ld", g_work[0], g_work[1], g_work[2]);
    for (i = 0; i < 3; i++) uno_task_cancel(t[i]);
    drain();
    for (i = 0; i < 3; i++) uno_task_join(t[i]);
    uno_sched_set_slice_us(2000);
}

/* ---- 8: when everyone is waiting, the scheduler hands the frame back ------- */
static uno_mutex_t g_gate = UNO_MUTEX_INIT;
static int g_through;
static void t_gate(void *a) { (void)a; uno_lock(&g_gate); g_through++; uno_unlock(&g_gate); }
static void test_idle_return(void)
{
    uno_task *t[4]; uno_task_info in; int i; unsigned long long t0;
    g_through = 0;
    uno_lock(&g_gate);                         /* main holds it */
    for (i = 0; i < 4; i++) t[i] = uno_task_spawn(t_gate, 0, 0, "gate");
    t0 = g_now;
    uno_sched_run(1000000);                    /* a whole second of budget */
    CHECK(g_now - t0 < 200, "spun for %llu us with nothing able to run", g_now - t0);
    CHECK(g_through == 0, "a waiter got through a held lock");
    for (i = 0; i < UNO_TASK_MAX; i++)
        if (uno_task_stat(i, &in) && strcmp(in.name, "gate") == 0)
            CHECK(in.switches <= 2, "a waiter was polled %lu times in one run", in.switches);
    uno_unlock(&g_gate);
    uno_sched_run(1000000);
    CHECK(g_through == 4, "through=%d after the unlock", g_through);
    for (i = 0; i < 4; i++) uno_task_join(t[i]);
}

/* ---- 9: a condition variable hands work across without waiting for frames -- */
static uno_mutex_t g_qm = UNO_MUTEX_INIT;
static uno_cond_t  g_qc = UNO_COND_INIT;
static int  g_slot = -1, g_qdone;
static long g_qsum;
static void t_prod(void *a)
{
    int i; (void)a;
    for (i = 1; i <= 1000; i++) {
        uno_lock(&g_qm);
        while (g_slot >= 0) uno_cond_wait(&g_qc, &g_qm);
        g_slot = i;
        uno_cond_signal(&g_qc);
        uno_unlock(&g_qm);
    }
    uno_lock(&g_qm); g_qdone = 1; uno_cond_signal(&g_qc); uno_unlock(&g_qm);
}
static void t_cons(void *a)
{
    (void)a;
    for (;;) {
        uno_lock(&g_qm);
        while (g_slot < 0 && !g_qdone) uno_cond_wait(&g_qc, &g_qm);
        if (g_slot < 0 && g_qdone) { uno_unlock(&g_qm); return; }
        g_qsum += g_slot; g_slot = -1;
        uno_cond_signal(&g_qc);
        uno_unlock(&g_qm);
    }
}
static void test_cond(void)
{
    uno_task *p, *c; uno_mutex_t m = UNO_MUTEX_INIT; uno_cond_t cv = UNO_COND_INIT;
    unsigned long long t0;
    g_slot = -1; g_qdone = 0; g_qsum = 0;
    p = uno_task_spawn(t_prod, 0, 0, "prod");
    c = uno_task_spawn(t_cons, 0, 0, "cons");
    uno_sched_run(10000000);                   /* ONE run must carry all 1000 */
    CHECK(g_qsum == 500500, "sum=%ld after one scheduler run", g_qsum);
    CHECK(uno_task_done(p) && uno_task_done(c), "producer/consumer finished");
    uno_task_join(p); uno_task_join(c);
    /* timed wait: nobody signals, so it must time out, on time */
    p = uno_task_spawn(t_sleep, (void *)(size_t)200, 0, "keepalive");
    uno_lock(&m); t0 = g_now;
    CHECK(uno_task_cond_wait_ms(&cv, &m, 50) == 0, "timed wait reported a signal");
    CHECK(g_now - t0 >= 50000 && g_now - t0 < 52000, "timed out after %llu us", g_now - t0);
    CHECK(uno_task_trylock(&m) == 0, "the lock was not retaken after the wait");
    uno_unlock(&m);
    uno_task_kill(p);
}

/* ---- 10: cancel, exit, detach --------------------------------------------- */
static int g_stage;
static void t_exit(void *a) { (void)a; g_stage = 1; uno_task_yield(); g_stage = 2; uno_task_exit(); g_stage = 3; }
static void t_quick(void *a) { (void)a; g_stage += 10; }
static void test_end(void)
{
    uno_task *t; long a0 = g_allocs, f0 = g_frees;
    g_stage = 0;
    t = uno_task_spawn(t_exit, 0, 0, "exit");
    drain();
    CHECK(g_stage == 2, "uno_task_exit returned (stage %d)", g_stage);
    uno_task_join(t);
    g_stage = 0;
    t = uno_task_spawn(t_quick, 0, 0, "quick");
    uno_task_detach(t);
    drain();
    CHECK(g_stage == 10, "detached task did not run");
    CHECK(g_allocs - a0 == 2 && g_frees - f0 == 2, "a detached task was not freed (%ld/%ld)",
          g_allocs - a0, g_frees - f0);
}

/* ---- 11: kill, and what happens to a lock the dead task held --------------- */
static uno_mutex_t g_held = UNO_MUTEX_INIT;
static void t_hold(void *a) { (void)a; uno_lock(&g_held); for (;;) uno_task_yield(); }
static void t_other(void *a) { (void)a; for (;;) uno_task_yield(); }
static void test_kill(void)
{
    uno_task *t, *o; long f0 = g_frees; int n, faults0;
    t = uno_task_spawn(t_hold, 0, 0, "holder");
    uno_sched_run(0);
    CHECK(uno_task_trylock(&g_held) == 0, "the holder does not hold");
    uno_task_kill(t);
    CHECK(g_frees - f0 == 1, "kill did not free the stack");
    CHECK(uno_task_count() == 0, "count after kill");
    faults0 = g_faults;
    uno_lock(&g_held);                          /* must not hang */
    CHECK(g_faults == faults0 + 1 && strstr(g_fault_why, "owner is gone"), "no report: %s", g_fault_why);
    uno_unlock(&g_held);
    /* relocking a lock you hold is reported, not waited on for ever */
    faults0 = g_faults;
    uno_lock(&g_held); uno_lock(&g_held);
    CHECK(g_faults == faults0 + 1 && strstr(g_fault_why, "relock"), "relock: %s", g_fault_why);
    uno_unlock(&g_held);
    /* by address range: what a module loader does before unmapping code */
    t = uno_task_spawn(t_hold, 0, 0, "in");
    o = uno_task_spawn(t_other, 0, 0, "out");
    uno_sched_run(0);
    n = uno_task_kill_range((const void *)(size_t)t_hold, (const char *)(size_t)t_hold + 1);
    CHECK(n == 1 && uno_task_count() == 1, "kill_range hit %d, %d left", n, uno_task_count());
    uno_task_kill(o);
    g_held.owner = 0;
}

/* ---- 12: a stack overrun is caught, and the stack's use is measurable ------ */
static void t_smash(void *a)
{
    (void)a;
    uno_task_yield();
    memset(g_last_blk, 0, 8);          /* what running off the end would do */
    uno_task_yield();
    g_stage = 99;                       /* must never be reached */
}
static int recurse(int n) { volatile char pad[256]; pad[0] = (char)n; return n ? recurse(n - 1) + pad[0] : 0; }
static void t_deep(void *a) { g_stage = recurse((int)(size_t)a); uno_task_yield(); }
static unsigned long used_by(const char *name)
{
    uno_task_info in; int i;
    for (i = 0; i < UNO_TASK_MAX; i++) if (uno_task_stat(i, &in) && strcmp(in.name, name) == 0) return in.stack_used;
    return 0;
}
static void test_stack(void)
{
    uno_task *t, *s, *d; int faults0 = g_faults; unsigned long us, ud;
    g_stage = 0;
    t = uno_task_spawn(t_smash, 0, UNO_TASK_STACK_MIN, "smash");
    uno_sched_run(0); uno_sched_run(0); uno_sched_run(0); uno_sched_run(0);
    CHECK(g_faults == faults0 + 1 && strcmp(g_fault_task, "smash") == 0 &&
          strstr(g_fault_why, "overrun"), "overrun not reported (%s: %s)", g_fault_task, g_fault_why);
    CHECK(g_stage != 99, "a task with a smashed stack was resumed");
    CHECK(uno_task_done(t) && uno_task_count() == 0, "the faulted task still counts as alive");
    uno_task_join(t);                   /* drops the slot; the block is leaked on purpose */
    g_allocs--;                         /* ...so keep the leak ledger honest */
    s = uno_task_spawn(t_deep, (void *)(size_t)4, 0, "shallow");
    d = uno_task_spawn(t_deep, (void *)(size_t)60, 0, "deep");
    uno_sched_run(0);
    us = used_by("shallow"); ud = used_by("deep");
    CHECK(us > 0 && ud > us + 56 * 256, "high-water marks: shallow %lu, deep %lu", us, ud);
    drain();
    uno_task_join(s); uno_task_join(d);
}

/* ---- 13: the table fills, refuses, and is reusable ------------------------- */
static void t_nop(void *a) { (void)a; }
static void test_table(void)
{
    static uno_task *t[UNO_TASK_MAX + 1]; int i;
    for (i = 0; i < UNO_TASK_MAX; i++) t[i] = uno_task_spawn(t_nop, 0, UNO_TASK_STACK_MIN, "n");
    CHECK(t[UNO_TASK_MAX - 1] != 0, "table smaller than UNO_TASK_MAX");
    CHECK(uno_task_spawn(t_nop, 0, UNO_TASK_STACK_MIN, "over") == 0, "spawn past the table");
    drain();
    for (i = 0; i < UNO_TASK_MAX; i++) uno_task_join(t[i]);
    t[0] = uno_task_spawn(t_nop, 0, 0, "again");
    CHECK(t[0] != 0, "table not reusable");
    uno_task_join(t[0]);                /* join from main drives the scheduler itself */
    CHECK(uno_task_count() == 0, "join returned before the task finished");
}

/* ---- 14: tasks can spawn and join tasks; main can wait on a task's lock ---- */
static long g_kids;
static void t_kid(void *a) { int i; (void)a; for (i = 0; i < 5; i++) { uno_task_yield(); } g_kids++; }
static void t_parent(void *a)
{
    uno_task *k[4]; int i; (void)a;
    for (i = 0; i < 4; i++) k[i] = uno_task_spawn(t_kid, 0, 0, "kid");
    for (i = 0; i < 4; i++) uno_task_join(k[i]);
    g_kids += 100;
}
static uno_mutex_t g_slow = UNO_MUTEX_INIT;
static void t_slowlock(void *a) { int i; (void)a; uno_lock(&g_slow); for (i = 0; i < 10; i++) uno_task_yield(); g_stage = 7; uno_unlock(&g_slow); }
static void test_nesting(void)
{
    uno_task *p;
    g_kids = 0;
    p = uno_task_spawn(t_parent, 0, 0, "parent");
    drain();
    CHECK(g_kids == 104, "kids=%ld", g_kids);
    uno_task_join(p);
    g_stage = 0;
    p = uno_task_spawn(t_slowlock, 0, 0, "slow");
    uno_sched_run(0);
    uno_lock(&g_slow);                  /* main waits, running the task meanwhile */
    CHECK(g_stage == 7, "main got a lock its owner had not released");
    uno_unlock(&g_slow);
    uno_task_join(p);
}

/* ---- 15: no clock at all --------------------------------------------------- */
static void t_noclk(void *a)
{
    int i; (void)a;
    for (i = 0; i < 640; i++) uno_task_checkpoint();
    uno_task_sleep_ms(1000);
    g_stage = 5;
}
static void test_noclock(void)
{
    uno_task *t; uno_task_info in; int i, found = 0;
    g_noclock = 1; g_stage = 0;
    t = uno_task_spawn(t_noclk, 0, 0, "noclk");
    drain();
    CHECK(g_stage == 5, "a task did not finish without a clock");
    for (i = 0; i < UNO_TASK_MAX; i++)
        if (uno_task_stat(i, &in) && strcmp(in.name, "noclk") == 0) { found = 1; break; }
    /* 640 checkpoints at 64 a slice = 10 yields, + the sleep's one, + the end */
    CHECK(found && in.switches == 12, "switches=%lu without a clock", found ? in.switches : 0ul);
    uno_task_join(t);
    g_noclock = 0;
}

/* ---- 16: a lot of switching ------------------------------------------------ */
static unsigned long long g_hops;
static void t_hop(void *a) { int i; (void)a; for (i = 0; i < 50000; i++) { g_hops++; uno_task_yield(); } }
static void test_stress(void)
{
    uno_task *t[8]; int i;
    g_hops = 0;
    for (i = 0; i < 8; i++) t[i] = uno_task_spawn(t_hop, 0, UNO_TASK_STACK_MIN, "hop");
    drain();
    CHECK(g_hops == 400000, "hops=%llu", g_hops);
    for (i = 0; i < 8; i++) uno_task_join(t[i]);
}

int main(void)
{
    long a0, f0;
    test_basic();
    a0 = g_allocs; f0 = g_frees;
    test_registers();
    test_fenv();
    test_lock();
    test_sleep();
    test_checkpoint();
    test_budget();
    test_idle_return();
    test_cond();
    test_end();
    test_kill();
    test_stack();
    test_table();
    test_nesting();
    test_noclock();
    test_stress();
    g_checks++;
    if (g_allocs - a0 != g_frees - f0) { g_failed++; printf("  FAIL leak: %ld allocs, %ld frees\n", g_allocs - a0, g_frees - f0); }
    g_checks++;
    if (uno_task_count() != 0) { g_failed++; printf("  FAIL %d tasks left alive\n", uno_task_count()); }
    printf("tier=%s  %d checks, %d failed  [%s]\n", UNO_TIER, g_checks, g_failed, g_failed ? "FAILURES" : "OK");
    return g_failed ? 1 : 0;
}
