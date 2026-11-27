/* ===========================================================================
 * pc64_tasks.c - the mechanism half of the task tier on pc64, and the two
 * places the shell hands tasks the processor.
 *
 * ../unosched/uno_task.c is the scheduler and is portable. It asks its port
 * for four things - memory, a clock, somewhere to report a fault - by NAME,
 * resolved at link time. That is deliberate: there is no init call to forget
 * and no ordering to get wrong, so a task spawned from an app's opened() hook
 * while the session is still being restored, before the first frame, works.
 *
 * WHEN TASKS RUN. Only when the main flow says so, which is in two places:
 *
 *   pc64_tasks_tick()     every frame: a small floor, so a task is never
 *                         starved by a desktop that repaints every frame
 *   pc64_tasks_idle_ms()  the frame loop's idle wait: tasks get the time the
 *                         loop would otherwise have slept
 *
 * A modal loop that calls neither (a dialog running its own loop) pauses
 * every task until it returns. That is a limit, not a hazard: a paused task
 * holds nothing the main flow can trip over except a lock, and waiting on a
 * lock from the main flow runs the tasks.
 *
 * WHAT A TASK MAY CALL. Anything an app's frame hook may call, with one
 * exception: nothing modal. A dialog opened from a task would run the shell's
 * input loop on the task's stack. A task reports to its app through state the
 * app's frame hook reads.
 * ======================================================================== */
#include "../unosched/uno_task.h"
#include "pc64_tasks.h"
#include "pc64_native.h"
#include "uno_debug.h"
#include "unolog.h"

void *malloc(unsigned long);
void  free(void *);
void  uno_pc64_delay_ms(int ms);

#define FLOOR_US 2000ul         /* per frame, even when the desktop is busy   */

void *uno_task_plat_alloc(unsigned long bytes) { return malloc(bytes); }
void  uno_task_plat_free(void *p) { free(p); }

/* Microseconds since the TSC started counting, or 0 when it was never
 * calibrated - which the scheduler reads as "no clock" and falls back to
 * counting checkpoints instead of measuring slices. The +1 keeps a real
 * reading from ever being that 0. */
unsigned long long uno_task_plat_now_us(void)
{
    unsigned long long per = uno_native_tsc_per_us();
    return per ? uno_native_rdtsc() / per + 1 : 0;
}

/* A fault here is a bug in whoever wrote the task, and the task (or the lock)
 * has already been dealt with by the time this is called. Rate-limited: a
 * loop that relocks every frame must not be able to fill the log. */
void uno_task_plat_fault(const char *task, const char *why)
{
    static unsigned said;
    uno_dbg_log("task '%s': %s", task, why);
    if (said < 32) {
        said++;
        ulog_err(LF_KERNEL, "task '%s': %s", task, why);
    }
}

void pc64_tasks_tick(void)
{
    if (uno_task_count()) uno_sched_run(FLOOR_US);
}

void pc64_tasks_idle_ms(int ms)
{
    if (ms <= 0) return;
    if (uno_task_count()) {
        unsigned long long t0 = uno_task_plat_now_us();
        uno_sched_run((unsigned long)ms * 1000ul);
        if (t0) {
            unsigned long long used = (uno_task_plat_now_us() - t0) / 1000ull;
            if (used >= (unsigned long long)ms) return;
            ms -= (int)used;
        }
    }
    uno_pc64_delay_ms(ms);
}

/* ---- the clocks a module reads ----------------------------------------------
 * Exported (pc64_modload.c) for unocxx's std::chrono and timed waits, and for
 * any module that wants better than uno_dbg_uptime_ms. Both come from the TSC
 * the scheduler already uses; the wall clock is anchored to the RTC once, on
 * its first read, and runs on the TSC after that, so it never steps backwards
 * between two reads in one boot. */

/* monotonic microseconds; 0 only before the TSC is calibrated */
unsigned long long uno_time_us(void) { return uno_task_plat_now_us(); }

static long long days_from_civil(int y, int m, int d)    /* Hinnant, m 1-12 */
{
    long long era, yoe, doy, doe;
    y -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = y - era * 400;
    doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;                   /* since 1970-01-01 */
}

/* microseconds since 1970-01-01 00:00 by the RTC (which is taken as UTC, as
 * the Clock app does); 0 with a dead CMOS */
unsigned long long uno_time_wall_us(void)
{
    static unsigned long long base_wall, base_mono;
    unsigned long long mono = uno_task_plat_now_us();
    if (!base_wall || !mono) {
        int y, mo, d, h, mi, s;
        unsigned long long w;
        /* uno_native_rtc_read returns 1 on SUCCESS (pc64_native.h) */
        if (!uno_native_rtc_read(&y, &mo, &d, &h, &mi, &s)) return 0;
        w = (unsigned long long)(days_from_civil(y, mo, d) * 86400ll +
                                 h * 3600ll + mi * 60ll + s) * 1000000ull;
        if (!mono) return w;                       /* no TSC yet: RTC only   */
        base_wall = w; base_mono = mono;
    }
    return base_wall + (mono - base_mono);
}
