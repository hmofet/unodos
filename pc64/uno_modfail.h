/* uno_modfail.h - a loaded module can fail without taking the machine down.
 *
 * Before this, abort() in a production build was `for (;;) {}`: any module
 * that called it, or any C++ module whose standard library hit a failed
 * allocation or a bad index (they end in abort when exceptions are off), hung
 * the desktop. Now a module failure is the module's problem:
 *
 *   uno_mod_fail(why)   from a module (exported; also what abort() becomes
 *                       when a module calls it). Never returns.
 *
 * What happens next depends on where the module's code was running:
 *
 *   on the main flow   the shell set a guard before it called into the module
 *                      (the top of its frame loop, which covers every hook and
 *                      every canvas callback). The call stack is abandoned back
 *                      to that guard, the module is marked failed, and the shell
 *                      replaces its window with a notice naming the reason.
 *   in a task          the task ends (uno_task_exit); the failure waits for the
 *                      shell's next frame, which handles it the same way.
 *   with no guard      (a kernel caller, or boot before the shell) it stays
 *                      what abort() always was: a panic.
 *
 * WHICH module failed is read off the return address: the loader keeps the
 * address range of every module it placed, so a module cannot fail in another
 * module's name, and the kernel's own abort() can tell a module caller from a
 * kernel one.
 *
 * What recovery does NOT give back: the module's heap blocks (allocations are
 * not tagged by owner) and its arena pages (the post-detach arena only returns
 * its most recent allocation). Reopening the app loads a fresh copy; the old
 * one's memory is lost until reboot. See pc64/MODULES.md "When a module fails"
 * and S-CXX in pc64/SPEC.md.
 */
#ifndef UNO_MODFAIL_H
#define UNO_MODFAIL_H

/* ---- module side ---------------------------------------------------------- */
void uno_mod_fail(const char *why) __attribute__((noreturn));

/* ---- kernel side ------------------------------------------------------------ */
/* the registry index of the module whose image holds `addr`, or -1 */
int  uno_mod_owner(const void *addr);
/* uno_mod_fail on behalf of the code at return address `ra` (the kernel's
 * abort() uses this; uno_mod_fail is this with its own return address) */
void uno_mod_fail_at(const void *ra, const char *why) __attribute__((noreturn));

/* A guard is a __builtin_setjmp buffer on the guard stack. The shell arms ONE
 * base guard at the top of every frame-loop iteration:
 *
 *     static uno_modguard g;
 *     for (;;) {
 *         if (__builtin_setjmp(g.jb)) handle_failures();   (a module failed)
 *         uno_modguard_base(&g);
 *         ...
 *
 * A failure on the main flow lands there. __builtin_setjmp has to be in the
 * frame that stays alive, which is why this is a macro-shaped protocol and not
 * a function. Pushed guards nest above the base for a call site that needs to
 * resume where it was (S-CXX uses one to call a module that fails on purpose). */
typedef struct uno_modguard {
    void *jb[5];                       /* __builtin_setjmp's buffer           */
    struct uno_modguard *prev;
    int   base;
} uno_modguard;

void uno_modguard_base(uno_modguard *g);   /* the bottom of the stack; 0 = none */
void uno_modguard_push(uno_modguard *g);
void uno_modguard_pop(uno_modguard *g);
/* if (UNO_MODGUARD_TRY(g)) { call the module; uno_modguard_pop(&g); }
 * else { it failed; the guard is already popped } */
#define UNO_MODGUARD_TRY(g) (uno_modguard_push(&(g)), __builtin_setjmp((g).jb) == 0)

/* The failures waiting for the shell, oldest first. 1 = *out filled. */
typedef struct {
    char file[16];                     /* "MAMMOTH.UNO", "(user)" for the slot */
    char why[112];
    const unsigned char *base, *end;   /* the image, for reaping its tasks      */
    int  in_task;                      /* it failed inside a task              */
} uno_modfailure;
int  uno_mod_failure_take(uno_modfailure *out);
/* has the module holding `addr` failed? (the shell refuses to call into it) */
int  uno_mod_failed(const void *addr);

#endif /* UNO_MODFAIL_H */
