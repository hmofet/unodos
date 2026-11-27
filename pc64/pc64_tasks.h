/* pc64_tasks.h - what pc64 adds around the portable task tier.
 *
 * The tasks themselves are ../unosched/uno_task.h; a module or a kernel file
 * that wants one includes that. This header is the two calls the SHELL makes
 * to give them time, and nothing an app needs.
 */
#ifndef PC64_TASKS_H
#define PC64_TASKS_H

/* Once per frame, from the main loop. Every task gets a floor of processor
 * time even while the desktop is busy repainting, so background work slows
 * down under load but never stops. One load and a branch when no task exists. */
void pc64_tasks_tick(void);

/* The shell's idle wait. With tasks runnable the wait is spent running them;
 * whatever is left of it is slept as before. This is what gives background
 * work most of the machine while the desktop is quiet, without the frame loop
 * ticking any faster than it did.
 *
 * NOT a replacement for uno_pc64_delay_ms: drivers use that to time hardware,
 * and a task running inside a driver's delay could call back into the driver
 * mid-operation. Only a loop that is at a point where an app's frame hook
 * could run may call this. */
void pc64_tasks_idle_ms(int ms);

#endif /* PC64_TASKS_H */
