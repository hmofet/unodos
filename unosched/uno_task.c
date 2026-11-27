/* uno_task.c - cooperative tasks. The contract is in uno_task.h.
 *
 * TWO HALVES. The policy (the table, round-robin, slices, sleep, the locks) is
 * portable C. The mechanism is one routine, uno__ctx_switch, written three
 * times below: x86-64 under the Microsoft convention (what pc64 is compiled
 * for), x86-64 under System V (the host), and aarch64.
 *
 * THE SWITCH SAVES ONLY WHAT A CALL PRESERVES. A task gives the processor up
 * by CALLING uno__ctx_switch, so the compiler has already saved anything it
 * cares about that a call may destroy. What is left is the callee-saved set,
 * the floating-point control words and the stack pointer. They are pushed on
 * the outgoing stack, the stack pointer is stored, the incoming one is loaded
 * and the same set is popped. A new task is started by building, by hand, the
 * frame that sequence expects, with the entry function as its return address.
 *
 * NOTHING HERE IS RE-ENTRANT AND NOTHING NEEDS TO BE: there is one processor
 * and a switch happens only inside a call into this file.
 */
#include "uno_task.h"
#include <stddef.h>
#include <string.h>

void *uno_task_plat_alloc(unsigned long bytes);
void  uno_task_plat_free(void *p);
unsigned long long uno_task_plat_now_us(void);
void  uno_task_plat_fault(const char *task, const char *why);

void uno__ctx_switch(void **save_sp, void *load_sp);

/* ===========================================================================
 * The mechanism
 * ======================================================================== */
#if defined(__x86_64__) && defined(_WIN64)
/* Microsoft x64: rbx rbp rdi rsi r12-r15 and xmm6-xmm15 survive a call, as do
 * MXCSR and the x87 control word. Arguments arrive in rcx, rdx.
 * Frame, low to high: mxcsr(4) fpcw(2) pad(2) | xmm6..xmm15 (160) |
 * r15 r14 r13 r12 rsi rdi rbx rbp | return address.                  240 bytes */
#define CTX_FRAME 240
__asm__(
"    .text\n"
"    .globl uno__ctx_switch\n"
"uno__ctx_switch:\n"
"    pushq %rbp\n"
"    pushq %rbx\n"
"    pushq %rdi\n"
"    pushq %rsi\n"
"    pushq %r12\n"
"    pushq %r13\n"
"    pushq %r14\n"
"    pushq %r15\n"
"    subq  $168, %rsp\n"
"    stmxcsr (%rsp)\n"
"    fnstcw  4(%rsp)\n"
"    movups %xmm6,    8(%rsp)\n"
"    movups %xmm7,   24(%rsp)\n"
"    movups %xmm8,   40(%rsp)\n"
"    movups %xmm9,   56(%rsp)\n"
"    movups %xmm10,  72(%rsp)\n"
"    movups %xmm11,  88(%rsp)\n"
"    movups %xmm12, 104(%rsp)\n"
"    movups %xmm13, 120(%rsp)\n"
"    movups %xmm14, 136(%rsp)\n"
"    movups %xmm15, 152(%rsp)\n"
"    movq  %rsp, (%rcx)\n"
"    movq  %rdx, %rsp\n"
"    ldmxcsr (%rsp)\n"
"    fldcw   4(%rsp)\n"
"    movups   8(%rsp), %xmm6\n"
"    movups  24(%rsp), %xmm7\n"
"    movups  40(%rsp), %xmm8\n"
"    movups  56(%rsp), %xmm9\n"
"    movups  72(%rsp), %xmm10\n"
"    movups  88(%rsp), %xmm11\n"
"    movups 104(%rsp), %xmm12\n"
"    movups 120(%rsp), %xmm13\n"
"    movups 136(%rsp), %xmm14\n"
"    movups 152(%rsp), %xmm15\n"
"    addq  $168, %rsp\n"
"    popq  %r15\n"
"    popq  %r14\n"
"    popq  %r13\n"
"    popq  %r12\n"
"    popq  %rsi\n"
"    popq  %rdi\n"
"    popq  %rbx\n"
"    popq  %rbp\n"
"    ret\n"
);

static void *ctx_make(unsigned char *lo, unsigned long bytes, void (*entry)(void))
{
    /* After the switch's `ret` the entry function must see what any function
     * sees on entry: rsp = 8 (mod 16), a return-address slot at [rsp], and 32
     * bytes of shadow space above it that it is free to write. */
    unsigned long long top = ((unsigned long long)(size_t)(lo + bytes)) & ~15ull;
    unsigned long long *r = (unsigned long long *)(size_t)(top - 56);
    unsigned char *f = (unsigned char *)r - CTX_FRAME;
    unsigned int mx; unsigned short cw;
    __asm__ volatile ("stmxcsr %0" : "=m"(mx));
    __asm__ volatile ("fnstcw %0" : "=m"(cw));
    memset(f, 0, CTX_FRAME);
    memcpy(f, &mx, 4);
    memcpy(f + 4, &cw, 2);
    r[-1] = (unsigned long long)(size_t)entry;     /* what `ret` pops        */
    r[0]  = 0;                                     /* entry never returns    */
    return f;
}

#elif defined(__x86_64__)
/* System V x86-64: rbx rbp r12-r15 survive a call, with MXCSR and the x87
 * control word. Arguments arrive in rdi, rsi.
 * Frame: mxcsr(4) fpcw(2) pad(2) | r15 r14 r13 r12 rbx rbp | return.  64 bytes */
#define CTX_FRAME 64
__asm__(
"    .text\n"
"    .globl uno__ctx_switch\n"
#ifdef __ELF__
"    .type uno__ctx_switch, @function\n"
#endif
"uno__ctx_switch:\n"
"    pushq %rbp\n"
"    pushq %rbx\n"
"    pushq %r12\n"
"    pushq %r13\n"
"    pushq %r14\n"
"    pushq %r15\n"
"    subq  $8, %rsp\n"
"    stmxcsr (%rsp)\n"
"    fnstcw  4(%rsp)\n"
"    movq  %rsp, (%rdi)\n"
"    movq  %rsi, %rsp\n"
"    ldmxcsr (%rsp)\n"
"    fldcw   4(%rsp)\n"
"    addq  $8, %rsp\n"
"    popq  %r15\n"
"    popq  %r14\n"
"    popq  %r13\n"
"    popq  %r12\n"
"    popq  %rbx\n"
"    popq  %rbp\n"
"    ret\n"
#ifdef __ELF__
"    .section .note.GNU-stack,\"\",@progbits\n"
"    .text\n"
#endif
);

static void *ctx_make(unsigned char *lo, unsigned long bytes, void (*entry)(void))
{
    unsigned long long top = ((unsigned long long)(size_t)(lo + bytes)) & ~15ull;
    unsigned long long *r = (unsigned long long *)(size_t)(top - 24);
    unsigned char *f = (unsigned char *)r - CTX_FRAME;
    unsigned int mx; unsigned short cw;
    __asm__ volatile ("stmxcsr %0" : "=m"(mx));
    __asm__ volatile ("fnstcw %0" : "=m"(cw));
    memset(f, 0, CTX_FRAME);
    memcpy(f, &mx, 4);
    memcpy(f + 4, &cw, 2);
    r[-1] = (unsigned long long)(size_t)entry;
    r[0]  = 0;
    return f;
}

#elif defined(__aarch64__)
/* AAPCS64 (and Windows on ARM, which keeps the same set): x19-x28, the frame
 * pointer x29, the link register x30 and the low halves of v8-v15 survive a
 * call. x18 is the platform's and is not touched. Arguments arrive in x0, x1.
 * Frame: x19..x28 (80) | x29 x30 (16) | d8..d15 (64) | fpcr pad (16). 176 bytes */
#define CTX_FRAME 176
__asm__(
"    .text\n"
"    .globl uno__ctx_switch\n"
#ifdef __ELF__
"    .type uno__ctx_switch, %function\n"
#endif
"uno__ctx_switch:\n"
"    sub  sp, sp, #176\n"
"    stp  x19, x20, [sp, #0]\n"
"    stp  x21, x22, [sp, #16]\n"
"    stp  x23, x24, [sp, #32]\n"
"    stp  x25, x26, [sp, #48]\n"
"    stp  x27, x28, [sp, #64]\n"
"    stp  x29, x30, [sp, #80]\n"
"    stp  d8,  d9,  [sp, #96]\n"
"    stp  d10, d11, [sp, #112]\n"
"    stp  d12, d13, [sp, #128]\n"
"    stp  d14, d15, [sp, #144]\n"
"    mrs  x9, fpcr\n"
"    str  x9, [sp, #160]\n"
"    mov  x9, sp\n"
"    str  x9, [x0]\n"
"    mov  sp, x1\n"
"    ldr  x9, [sp, #160]\n"
"    msr  fpcr, x9\n"
"    ldp  x19, x20, [sp, #0]\n"
"    ldp  x21, x22, [sp, #16]\n"
"    ldp  x23, x24, [sp, #32]\n"
"    ldp  x25, x26, [sp, #48]\n"
"    ldp  x27, x28, [sp, #64]\n"
"    ldp  x29, x30, [sp, #80]\n"
"    ldp  d8,  d9,  [sp, #96]\n"
"    ldp  d10, d11, [sp, #112]\n"
"    ldp  d12, d13, [sp, #128]\n"
"    ldp  d14, d15, [sp, #144]\n"
"    add  sp, sp, #176\n"
"    ret\n"
#ifdef __ELF__
"    .section .note.GNU-stack,\"\",%progbits\n"
"    .text\n"
#endif
);

static void *ctx_make(unsigned char *lo, unsigned long bytes, void (*entry)(void))
{
    /* `ret` branches to x30, so the entry function goes in that slot. The
     * stack pointer it starts with only has to be 16-aligned. */
    unsigned long long top = ((unsigned long long)(size_t)(lo + bytes)) & ~15ull;
    unsigned long long *f = (unsigned long long *)(size_t)(top - 16 - CTX_FRAME);
    unsigned long long fpcr;
    __asm__ volatile ("mrs %0, fpcr" : "=r"(fpcr));
    memset(f, 0, CTX_FRAME);
    f[11] = (unsigned long long)(size_t)entry;     /* x30 */
    f[20] = fpcr;
    return f;
}

#else
#  error "uno_task: no context switch for this target"
#endif

/* ===========================================================================
 * The policy
 * ======================================================================== */
#define FILL       0xC5         /* what an untouched stack byte holds         */
#define CANARY     64           /* bytes at the low end checked every switch  */
#define NOCLK_CALLS 64          /* checkpoints per slice when there is no clock */

struct uno_task {
    void          *sp;          /* saved stack pointer while not running      */
    unsigned char *stack;       /* low end; also the start of the allocation  */
    unsigned long  stack_bytes;
    uno_task_fn    fn;
    void          *arg;
    unsigned long long wake_us, slice_t0, run_us;
    unsigned long  switches, slice_calls;
    unsigned char  state, detached, cancel, waited;
    char           name[16];
};

static uno_task *g_tab[UNO_TASK_MAX];
static int       g_nslots;      /* occupied table entries                     */
static int       g_nalive;      /* of those, READY or SLEEP                   */
static uno_task *g_cur;         /* 0 = the main flow                          */
static void     *g_main_sp;
static unsigned long g_slice_us = 2000;
static int       g_rr;          /* where the next pass starts                 */
static int       g_in_pass;
static unsigned long g_events;  /* bumped by anything that may unblock a task */
static char      g_main_token;  /* the main flow's identity as a lock owner   */

static int alive(const uno_task *t)
{ return t->state == UNO_TS_READY || t->state == UNO_TS_SLEEP; }

static void set_dead(uno_task *t, int state)
{
    if (alive(t)) g_nalive--;
    t->state = (unsigned char)state;
    g_events++;
}

static int canary_ok(const uno_task *t)
{
    int i;
    for (i = 0; i < CANARY; i++) if (t->stack[i] != FILL) return 0;
    return 1;
}

/* Drop the slot and, unless the task faulted, its memory. A faulted task ran
 * off the end of its stack; the allocator's header sits just below, so the
 * block is left alone rather than handed back to a heap it may have damaged. */
static void release(uno_task *t)
{
    int i;
    for (i = 0; i < UNO_TASK_MAX; i++)
        if (g_tab[i] == t) { g_tab[i] = 0; g_nslots--; break; }
    if (i == UNO_TASK_MAX) return;
    if (alive(t)) g_nalive--;
    if (t->state != UNO_TS_FAULT) uno_task_plat_free(t->stack);
}

static void finish(uno_task *t)
{
    set_dead(t, UNO_TS_DONE);
    for (;;) uno__ctx_switch(&t->sp, g_main_sp);    /* never resumed          */
}

static void task_entry(void)
{
    uno_task *t = g_cur;
    t->fn(t->arg);
    finish(t);
}

static void run(uno_task *t)
{
    unsigned long long t0 = uno_task_plat_now_us();
    t->slice_t0 = t0;
    t->slice_calls = 0;
    t->waited = 0;
    g_cur = t;
    uno__ctx_switch(&g_main_sp, t->sp);
    g_cur = 0;
    t->switches++;
    if (t0) t->run_us += uno_task_plat_now_us() - t0;
    if (!canary_ok(t) && t->state != UNO_TS_FAULT) {
        set_dead(t, UNO_TS_FAULT);
        uno_task_plat_fault(t->name, "stack overrun");
    }
}

/* One round-robin pass. Returns 1 if anything happened that could let a task
 * get further: a task ran and did not end its slice waiting, or something was
 * unlocked, signalled, woken or finished. `deadline` 0 = no limit. */
static int pass(unsigned long long deadline)
{
    unsigned long ev0 = g_events;
    int i, progressed = 0;
    g_in_pass = 1;
    for (i = 0; i < UNO_TASK_MAX; i++) {
        int k = (g_rr + i) % UNO_TASK_MAX;
        uno_task *t = g_tab[k];
        unsigned long long now;
        if (!t) continue;
        if (t->state == UNO_TS_SLEEP) {
            now = uno_task_plat_now_us();
            if (now && now < t->wake_us) continue;
            t->state = UNO_TS_READY;
            g_events++;
        }
        if (t->state == UNO_TS_READY) {
            run(t);
            if (!t->waited) progressed = 1;
        }
        if (!alive(t) && t->detached) release(t);
        if (deadline && uno_task_plat_now_us() >= deadline) {
            g_rr = (k + 1) % UNO_TASK_MAX;
            break;
        }
    }
    g_in_pass = 0;
    return progressed || g_events != ev0;
}

/* Give the processor away. `waited` says the caller is only re-checking a
 * condition, which is what lets the scheduler stop when everyone is waiting. */
static void yield_as(int waited)
{
    uno_task *t = g_cur;
    if (t) {
        t->waited = (unsigned char)waited;
        uno__ctx_switch(&t->sp, g_main_sp);
    } else if (!g_in_pass && g_nslots) {
        pass(0);
    }
}

/* ---- lifecycle ----------------------------------------------------------- */
uno_task *uno_task_spawn(uno_task_fn fn, void *arg, unsigned long stack_bytes,
                         const char *name)
{
    unsigned char *blk;
    uno_task *t;
    int slot, i;
    if (!fn) return 0;
    if (!stack_bytes) stack_bytes = UNO_TASK_STACK_DEF;
    if (stack_bytes < UNO_TASK_STACK_MIN) stack_bytes = UNO_TASK_STACK_MIN;
    stack_bytes = (stack_bytes + 15ul) & ~15ul;
    for (slot = 0; slot < UNO_TASK_MAX && g_tab[slot]; slot++) { }
    if (slot == UNO_TASK_MAX) return 0;
    /* One block, the stack below the record. A stack grows DOWN, so an
     * overrun walks away from the record instead of through it. */
    blk = (unsigned char *)uno_task_plat_alloc(stack_bytes + sizeof *t + 16);
    if (!blk) return 0;
    memset(blk, FILL, stack_bytes);
    t = (uno_task *)(blk + stack_bytes);
    memset(t, 0, sizeof *t);
    t->stack = blk;
    t->stack_bytes = stack_bytes;
    t->fn = fn;
    t->arg = arg;
    for (i = 0; name && name[i] && i < (int)sizeof t->name - 1; i++)
        t->name[i] = name[i];
    t->name[i] = 0;
    t->sp = ctx_make(blk, stack_bytes, task_entry);
    t->state = UNO_TS_READY;
    g_tab[slot] = t;
    g_nslots++;
    g_nalive++;
    g_events++;
    return t;
}

int uno_task_done(const uno_task *t) { return !t || !alive(t); }

void uno_task_join(uno_task *t)
{
    if (!t || t == g_cur) return;
    while (alive(t)) yield_as(1);
    release(t);
}

void uno_task_detach(uno_task *t)
{
    if (!t) return;
    t->detached = 1;
    if (!alive(t) && t != g_cur) release(t);
}

void uno_task_cancel(uno_task *t) { if (t) t->cancel = 1; }

void uno_task_kill(uno_task *t)
{
    if (!t) return;
    if (t == g_cur) { t->detached = 1; finish(t); }
    if (alive(t)) set_dead(t, UNO_TS_DONE);
    release(t);
}

int uno_task_kill_range(const void *lo, const void *hi)
{
    int i, n = 0;
    for (i = 0; i < UNO_TASK_MAX; i++) {
        uno_task *t = g_tab[i];
        const void *f;
        if (!t) continue;
        f = (const void *)(size_t)t->fn;
        if ((const char *)f < (const char *)lo || (const char *)f >= (const char *)hi)
            continue;
        n++;
        if (t == g_cur) { t->cancel = 1; t->detached = 1; continue; }
        uno_task_kill(t);
    }
    return n;
}

/* ---- inside a task ------------------------------------------------------- */
uno_task *uno_task_self(void) { return g_cur; }
const char *uno_task_name(const uno_task *t) { return t ? t->name : "main"; }
int  uno_task_cancelled(void) { return g_cur ? g_cur->cancel : 0; }
void uno_task_exit(void) { if (g_cur) finish(g_cur); }
void uno_task_yield(void) { yield_as(0); }

void uno_task_checkpoint(void)
{
    uno_task *t = g_cur;
    if (!t) return;
    if (t->slice_t0) {
        if (uno_task_plat_now_us() - t->slice_t0 < g_slice_us) return;
    } else if (++t->slice_calls < NOCLK_CALLS) {
        return;
    }
    yield_as(0);
}

void uno_task_sleep_ms(unsigned ms)
{
    unsigned long long now = uno_task_plat_now_us();
    unsigned long long until = now + (unsigned long long)ms * 1000ull;
    uno_task *t = g_cur;
    if (!now) { yield_as(1); return; }          /* no clock: one turn        */
    if (t) {
        t->wake_us = until;
        t->state = UNO_TS_SLEEP;
        yield_as(1);
    } else {
        while (uno_task_plat_now_us() < until) yield_as(1);
    }
}

/* ---- the scheduler ------------------------------------------------------- */
int uno_sched_run(unsigned long budget_us)
{
    unsigned long long t0;
    if (g_cur || g_in_pass) return g_nalive;
    if (!g_nslots) return 0;
    t0 = uno_task_plat_now_us();
    for (;;) {
        int progressed = pass(t0 && budget_us ? t0 + budget_us : 0);
        if (!progressed || !budget_us || !t0) break;
        if (uno_task_plat_now_us() - t0 >= budget_us) break;
    }
    return g_nalive;
}

void uno_sched_set_slice_us(unsigned long us) { g_slice_us = us ? us : 2000; }
int  uno_task_count(void) { return g_nalive; }

int uno_task_runnable(void)
{
    unsigned long long now = 0;
    int i, n = 0;
    if (!g_nalive) return 0;
    for (i = 0; i < UNO_TASK_MAX; i++) {
        const uno_task *t = g_tab[i];
        if (!t) continue;
        if (t->state == UNO_TS_READY) n++;
        else if (t->state == UNO_TS_SLEEP) {
            if (!now) now = uno_task_plat_now_us();
            if (!now || now >= t->wake_us) n++;
        }
    }
    return n;
}

int uno_task_stat(int i, uno_task_info *out)
{
    const uno_task *t;
    unsigned long u;
    if (i < 0 || i >= UNO_TASK_MAX || !(t = g_tab[i])) return 0;
    if (!out) return 1;
    for (u = 0; u < t->stack_bytes && t->stack[u] == FILL; u++) { }
    out->name = t->name;
    out->state = t->state;
    out->stack_bytes = t->stack_bytes;
    out->stack_used = t->stack_bytes - u;
    out->run_us = t->run_us;
    out->switches = t->switches;
    return 1;
}

/* ---- sync ---------------------------------------------------------------- */
static void *me(void) { return g_cur ? (void *)g_cur : (void *)&g_main_token; }

static int owner_alive(const void *o)
{
    int i;
    if (o == (const void *)&g_main_token) return 1;
    for (i = 0; i < UNO_TASK_MAX; i++)
        if ((const void *)g_tab[i] == o) return alive(g_tab[i]);
    return 0;
}

void uno_task_lock(uno_task_mutex *m)
{
    void *self = me();
    if (m->owner == self) {
        /* Waiting here would wait for ourselves, for ever. Say so and go on. */
        uno_task_plat_fault(uno_task_name(g_cur), "relock of a lock it already holds");
        return;
    }
    while (m->owner) {
        if (!owner_alive(m->owner)) {
            uno_task_plat_fault(uno_task_name(g_cur),
                                "lock owner is gone; taking the lock over");
            break;
        }
        yield_as(1);
    }
    m->owner = self;
}

int uno_task_trylock(uno_task_mutex *m)
{
    if (m->owner && owner_alive(m->owner)) return 0;
    m->owner = me();
    return 1;
}

void uno_task_unlock(uno_task_mutex *m)
{
    m->owner = 0;
    g_events++;
}

void uno_task_cond_wait(uno_task_cond *c, uno_task_mutex *m)
{
    unsigned long s = c->seq;
    uno_task_unlock(m);
    while (c->seq == s) {
        if (!g_cur && !g_nalive) {
            /* main is the only flow left, and it is here: nobody can signal */
            uno_task_plat_fault("main", "waits on a condition nobody can signal");
            break;
        }
        yield_as(1);
    }
    uno_task_lock(m);
}

int uno_task_cond_wait_ms(uno_task_cond *c, uno_task_mutex *m, unsigned ms)
{
    unsigned long s = c->seq;
    unsigned long long now = uno_task_plat_now_us();
    unsigned long long until = now + (unsigned long long)ms * 1000ull;
    int got = 0;
    uno_task_unlock(m);
    for (;;) {
        if (c->seq != s) { got = 1; break; }
        if (!now) { yield_as(1); got = (c->seq != s); break; }
        if (uno_task_plat_now_us() >= until) break;
        yield_as(1);
    }
    uno_task_lock(m);
    return got;
}

void uno_task_cond_signal(uno_task_cond *c)
{
    c->seq++;
    g_events++;
}
