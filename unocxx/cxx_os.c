/* unocxx/cxx_os.c - what GCC's C++ runtime asks of an operating system,
 * answered by UnoDOS.
 *
 * x86_64-w64-mingw32's libstdc++ was built for Windows, so the pieces of it a
 * module links reach for Win32: threads, critical sections, condition
 * variables, thread-local storage, a C runtime. This file supplies exactly
 * those names, on top of the task tier (../unosched/uno_task.h) and the
 * kernel's exports. Nothing here is a kernel export: it is linked into each
 * C++ module, and the names are an implementation detail of one compiler's
 * standard library. A different toolchain would bring a different list.
 *
 * Three groups, each REPLACING a whole archive member so the linker never
 * pulls the original (a partial replacement would collide on the names left
 * behind):
 *
 *   libgcc.a    gthr-win32.o, gthr-win32-cond.o   mutexes, once, keys, conds
 *   libgcc_eh.a gthr-win32-thread.o, emutls.o     threads, thread_local
 *                (libgcc_eh.a is not linked at all: it is also the unwinder)
 *   Win32 / msvcrt fill-ins the rest of libstdc++ names directly.
 *
 * "Thread" here means task: one processor, no preemption, a switch only where
 * code yields. A std::mutex held across a yield excludes everyone else; one
 * never held across a yield costs a store. See ../unosched/README.md.
 */
#include <stddef.h>
#include <stdarg.h>
#include "uno_task.h"

/* ---- kernel imports (pc64_modload.c kExports) ----------------------------- */
void  *malloc(size_t n);
void  *calloc(size_t n, size_t sz);
void  *realloc(void *p, size_t n);
void   free(void *p);
void  *memset(void *d, int c, size_t n);
void  *memcpy(void *d, const void *s, size_t n);
size_t strlen(const char *s);
int    vsnprintf(char *b, size_t n, const char *f, va_list ap);
char  *strerror(int e);
unsigned long long uno_time_us(void);         /* monotonic, 0 = no clock */
unsigned long long uno_time_wall_us(void);    /* microseconds since 1970 */
void   uno_mod_fail(const char *why);         /* never returns           */
void   unolog(int sev, int fac, const char *fmt, ...);

/* the module's own abort: a module failure, never a machine panic */
void abort(void) { uno_mod_fail("abort() called"); for (;;) { } }

/* ============================================================================
 * Per-flow storage: Win32 TLS keys, GCC's emulated thread_local, errno.
 * A "flow" is a task, or the main flow (task pointer 0). Looked up by a short
 * list walk: a module has a handful of threads, not hundreds.
 * ========================================================================= */
#define CXX_KEYS 64
typedef struct flow {
    void         *task;            /* uno_task_self(), 0 = main              */
    void         *key[CXX_KEYS];
    void        **emu;             /* emutls blocks by object index (1-based) */
    unsigned long nemu;
    int           err;             /* errno                                  */
    unsigned      last_error;      /* GetLastError                           */
    struct flow  *next;
} flow;

static flow  g_main_flow;
static flow *g_flows;              /* every flow but main                     */

static flow *cur_flow(void)
{
    void *t = uno_task_self();
    flow *f;
    if (!t) return &g_main_flow;
    for (f = g_flows; f; f = f->next) if (f->task == t) return f;
    f = (flow *)calloc(1, sizeof *f);
    if (!f) uno_mod_fail("out of memory for thread-local storage");
    f->task = t; f->next = g_flows; g_flows = f;
    return f;
}

static void (*g_key_dtor[CXX_KEYS])(void *);
static unsigned char g_key_used[CXX_KEYS];

/* run the key destructors for a flow that is ending, then forget it */
static void flow_end(void *task)
{
    flow **pp, *f = 0;
    int k, round;
    for (pp = &g_flows; *pp; pp = &(*pp)->next)
        if ((*pp)->task == task) { f = *pp; *pp = f->next; break; }
    if (!f) return;
    for (round = 0; round < 4; round++) {          /* POSIX: a few passes    */
        int any = 0;
        for (k = 0; k < CXX_KEYS; k++) {
            void *v = f->key[k];
            if (v && g_key_used[k] && g_key_dtor[k]) { f->key[k] = 0; g_key_dtor[k](v); any = 1; }
        }
        if (!any) break;
    }
    if (f->emu) {
        unsigned long i;
        for (i = 0; i < f->nemu; i++) if (f->emu[i]) free(((void **)f->emu[i])[-1]);
        free(f->emu);
    }
    free(f);
}

int *_errno(void) { return &cur_flow()->err; }

/* ---- emutls: GCC's thread_local on targets without native TLS ------------- */
struct __emutls_object {
    size_t size, align;
    union { size_t offset; void *ptr; } loc;   /* 1-based index once assigned */
    void *templ;
};
static size_t g_emu_count;

void *__emutls_get_address(struct __emutls_object *o)
{
    flow *f = cur_flow();
    size_t i;
    void *raw, *p;
    size_t al;
    if (!o->loc.offset) o->loc.offset = ++g_emu_count;
    i = o->loc.offset;
    if (i > f->nemu) {
        size_t n = g_emu_count + 8, j;
        void **e = (void **)realloc(f->emu, n * sizeof *e);
        if (!e) uno_mod_fail("out of memory for thread_local");
        for (j = f->nemu; j < n; j++) e[j] = 0;
        f->emu = e; f->nemu = n;
    }
    if (f->emu[i - 1]) return f->emu[i - 1];
    al = o->align < sizeof(void *) ? sizeof(void *) : o->align;
    raw = malloc(o->size + al + sizeof(void *));
    if (!raw) uno_mod_fail("out of memory for thread_local");
    p = (void *)(((size_t)raw + sizeof(void *) + al - 1) & ~(al - 1));
    ((void **)p)[-1] = raw;                      /* what flow_end frees      */
    if (o->templ) memcpy(p, o->templ, o->size); else memset(p, 0, o->size);
    f->emu[i - 1] = p;
    return p;
}

void __emutls_register_common(struct __emutls_object *o, size_t size,
                              size_t align, void *templ)
{
    if (o->size < size) { o->size = size; o->templ = 0; }
    if (o->align < align) o->align = align;
    if (templ && size == o->size) o->templ = templ;
}

/* ============================================================================
 * Threads (gthr-win32-thread.o). A __gthread_t is the uno_task pointer, or 1
 * for the main flow, so __gthr_win32_self agrees with what create returned.
 * ========================================================================= */
#define MAIN_ID ((void *)1)
#define CXX_THREAD_STACK (256ul * 1024)

typedef struct thr {
    uno_task    *task;
    void      *(*fn)(void *);
    void        *arg, *ret;
    int          finished, detached;
    struct thr  *next;
} thr;
static thr *g_thr;

static thr *thr_find(void *task)
{
    thr *t;
    for (t = g_thr; t; t = t->next) if (t->task == task) return t;
    return 0;
}

static void thr_unlink(thr *x)
{
    thr **pp;
    for (pp = &g_thr; *pp; pp = &(*pp)->next) if (*pp == x) { *pp = x->next; return; }
}

static void thr_tramp(void *a)
{
    thr *t = (thr *)a;
    t->ret = t->fn(t->arg);
    flow_end(uno_task_self());
    t->finished = 1;
    if (t->detached) free(t);        /* nobody will join it               */
}

int __gthr_win32_create(void **out, void *(*fn)(void *), void *arg)
{
    thr *t = (thr *)calloc(1, sizeof *t);
    if (!t) return 12;                          /* ENOMEM                   */
    t->fn = fn; t->arg = arg;
    t->task = uno_task_spawn(thr_tramp, t, CXX_THREAD_STACK, "c++ thread");
    if (!t->task) { free(t); return 11; }       /* EAGAIN                   */
    t->next = g_thr; g_thr = t;
    *out = t->task;
    return 0;
}

int __gthr_win32_join(void *id, void **ret)
{
    thr *t = thr_find(id);
    if (!t) return 3;                           /* ESRCH                    */
    uno_task_join(t->task);
    if (ret) *ret = t->ret;
    thr_unlink(t); free(t);
    return 0;
}

int __gthr_win32_detach(void *id)
{
    thr *t = thr_find(id);
    if (!t) return 3;
    thr_unlink(t);
    uno_task_detach(t->task);                   /* the task frees itself    */
    if (t->finished) free(t);                   /* else the trampoline does */
    else t->detached = 1;
    return 0;
}

void *__gthr_win32_self(void)
{
    void *t = uno_task_self();
    return t ? t : MAIN_ID;
}

int __gthr_win32_equal(void *a, void *b) { return a == b; }
int __gthr_win32_yield(void) { uno_task_yield(); return 0; }

/* ---- once ----------------------------------------------------------------- */
typedef struct { int done; long started; } gonce;   /* {0, -1} initially    */

int __gthr_win32_once(gonce *o, void (*fn)(void))
{
    if (o->done) return 0;
    if (o->started != -1) {                     /* another flow is inside fn */
        while (!o->done) uno_task_yield();
        return 0;
    }
    o->started = 0;
    fn();
    o->done = 1;
    return 0;
}

/* ---- keys ----------------------------------------------------------------- */
int __gthr_win32_key_create(unsigned *key, void (*dtor)(void *))
{
    int k;
    for (k = 0; k < CXX_KEYS; k++)
        if (!g_key_used[k]) { g_key_used[k] = 1; g_key_dtor[k] = dtor; *key = (unsigned)k; return 0; }
    return 11;
}
int __gthr_win32_key_delete(unsigned key)
{
    if (key >= CXX_KEYS) return 22;
    g_key_used[key] = 0; g_key_dtor[key] = 0;
    return 0;
}
void *__gthr_win32_getspecific(unsigned key)
{
    return key < CXX_KEYS ? cur_flow()->key[key] : 0;
}
int __gthr_win32_setspecific(unsigned key, const void *v)
{
    if (key >= CXX_KEYS) return 22;
    cur_flow()->key[key] = (void *)v;
    return 0;
}
/* mingw's hook for a key destructor (thread_local objects with destructors) */
int __mingwthr_key_dtor(unsigned long key, void (*dtor)(void *))
{
    if (key < CXX_KEYS) g_key_dtor[key] = dtor;
    return 0;
}

/* ============================================================================
 * Mutexes on the CRITICAL_SECTION layout libstdc++ was compiled against.
 * OwningThread doubles as the uno_task_mutex (one pointer: its owner);
 * LockSemaphore records which flow holds it so a critical section can be
 * re-entered, which is Win32's (and so std::recursive_mutex's) meaning.
 * ========================================================================= */
typedef struct {
    void *DebugInfo;
    int   LockCount, RecursionCount;
    void *OwningThread;            /* the uno_task_mutex                     */
    void *LockSemaphore;           /* holder's flow id                       */
    void *SpinCount;
} gmutex;
typedef struct { void *Ptr; } gcond;         /* Ptr: the uno_task_cond seq   */

static void *my_id(void) { void *t = uno_task_self(); return t ? t : MAIN_ID; }
#define TM(m) ((uno_task_mutex *)&(m)->OwningThread)

void __gthr_win32_mutex_init_function(gmutex *m) { memset(m, 0, sizeof *m); }
void __gthr_win32_mutex_destroy(gmutex *m) { (void)m; }

int __gthr_win32_mutex_lock(gmutex *m)
{
    void *id = my_id();
    if (m->RecursionCount > 0 && m->LockSemaphore == id) { m->RecursionCount++; return 0; }
    uno_task_lock(TM(m));
    m->LockSemaphore = id; m->RecursionCount = 1;
    return 0;
}

int __gthr_win32_mutex_unlock(gmutex *m)
{
    if (m->RecursionCount <= 0) return 1;
    if (--m->RecursionCount == 0) { m->LockSemaphore = 0; uno_task_unlock(TM(m)); }
    return 0;
}

/* std::mutex::try_lock: busy (1) when someone else holds it AND when the
 * caller already does, as the inline Win32 version reports it */
int __gthr_win32_mutex_trylock(gmutex *m)
{
    if (m->RecursionCount > 0) return 1;
    if (!uno_task_trylock(TM(m))) return 1;
    m->LockSemaphore = my_id(); m->RecursionCount = 1;
    return 0;
}

int __gthr_win32_recursive_mutex_trylock(gmutex *m)
{
    void *id = my_id();
    if (m->RecursionCount > 0 && m->LockSemaphore == id) { m->RecursionCount++; return 0; }
    if (m->RecursionCount > 0 || !uno_task_trylock(TM(m))) return 1;
    m->LockSemaphore = id; m->RecursionCount = 1;
    return 0;
}

/* ---- conditions (gthr-win32-cond.o) ---------------------------------------- */
struct gtimespec { long long tv_sec; long tv_nsec; };   /* mingw64 timespec */

void __gthr_win32_cond_init_function(gcond *c) { c->Ptr = 0; }
int  __gthr_win32_cond_broadcast(gcond *c) { uno_task_cond_signal((uno_task_cond *)&c->Ptr); return 0; }
int  __gthr_win32_cond_signal(gcond *c)    { uno_task_cond_signal((uno_task_cond *)&c->Ptr); return 0; }

static int cond_wait_ms(gcond *c, gmutex *m, long ms)    /* ms < 0 = forever */
{
    int depth = m->RecursionCount, r = 1;
    void *id = m->LockSemaphore;
    m->RecursionCount = 0; m->LockSemaphore = 0;
    if (ms < 0) uno_task_cond_wait((uno_task_cond *)&c->Ptr, TM(m));
    else r = uno_task_cond_wait_ms((uno_task_cond *)&c->Ptr, TM(m), (unsigned)ms);
    m->RecursionCount = depth; m->LockSemaphore = id;
    return r ? 0 : 138;                          /* mingw's ETIMEDOUT        */
}

int __gthr_win32_cond_wait(gcond *c, gmutex *m) { return cond_wait_ms(c, m, -1); }

/* the deadline is wall-clock time, as SleepConditionVariableCS's caller in
 * libgcc computed it from GetSystemTimeAsFileTime */
unsigned __gthr_win32_abs_to_rel_time(const struct gtimespec *t)
{
    long long now = (long long)uno_time_wall_us();
    long long at  = t->tv_sec * 1000000ll + t->tv_nsec / 1000;
    long long ms  = (at - now + 999) / 1000;
    return ms <= 0 ? 0u : ms > 0x7fffffffll ? 0x7fffffffu : (unsigned)ms;
}

int __gthr_win32_cond_timedwait(gcond *c, gmutex *m, const struct gtimespec *t)
{
    return cond_wait_ms(c, m, (long)__gthr_win32_abs_to_rel_time(t));
}

/* gthr's "are there threads at all" switch (MinGW's -mthreads variable) */
int _CRT_MT = 1;

/* ============================================================================
 * The rest of Win32 that libstdc++ names directly. Each also gets the
 * __imp_ cell a dllimport-declared caller loads it through; tools/mkcxx.py
 * generates those cells for every __imp_ reference, so they are not here.
 * ========================================================================= */
#define WINAPI __attribute__((ms_abi))

unsigned WINAPI GetLastError(void) { return cur_flow()->last_error; }
void WINAPI SetLastError(unsigned e) { cur_flow()->last_error = e; }
int  WINAPI CloseHandle(void *h) { (void)h; return 1; }
unsigned WINAPI GetThreadId(void *h) { return (unsigned)(size_t)h; }
void WINAPI Sleep(unsigned ms) { if (ms) uno_task_sleep_ms(ms); else uno_task_yield(); }
void *WINAPI LocalFree(void *p) { free(p); return 0; }
/* libstdc++'s thread_local destructors pin "the DLL" while they are pending.
 * A module is not unloaded under them, so there is nothing to pin. */
int WINAPI GetModuleHandleExW(unsigned flags, const void *name, void **out)
{ (void)flags; (void)name; if (out) *out = (void *)1; return 1; }
int WINAPI FreeLibrary(void *h) { (void)h; return 1; }

/* system_error's message: the text, in a buffer the caller LocalFree()s */
unsigned WINAPI FormatMessageA(unsigned flags, const void *src, unsigned id,
                               unsigned lang, char *buf, unsigned n, va_list *a)
{
    const char *s = strerror((int)id);
    size_t len = strlen(s);
    (void)src; (void)lang; (void)a;
    if (flags & 0x100) {                         /* FORMAT_MESSAGE_ALLOCATE_BUFFER */
        char *p = (char *)malloc(len + 1);
        if (!p) return 0;
        memcpy(p, s, len + 1);
        *(char **)buf = p;
        return (unsigned)len;
    }
    if (!n) return 0;
    if (len >= n) len = n - 1;
    memcpy(buf, s, len); buf[len] = 0;
    return (unsigned)len;
}

typedef struct {
    unsigned short arch, rsv; unsigned page;
    void *amin, *amax; size_t mask;
    unsigned ncpu, type, gran; unsigned short level, rev;
} SYSINFO;
/* std::thread::hardware_concurrency(): one, and that is the truth */
void WINAPI GetSystemInfo(SYSINFO *s)
{
    memset(s, 0, sizeof *s);
    s->arch = 9; s->page = 4096; s->ncpu = 1; s->gran = 65536; s->mask = 1;
}

/* 100 ns units since 1601-01-01 */
void WINAPI GetSystemTimeAsFileTime(unsigned long long *ft)
{
    *ft = uno_time_wall_us() * 10ull + 116444736000000000ull;
}

/* ---- C runtime fill-ins ----------------------------------------------------- */
struct gtimeval { long tv_sec, tv_usec; };       /* mingw: 32-bit longs      */
int gettimeofday(struct gtimeval *tv, void *tz)
{
    unsigned long long us = uno_time_wall_us();
    (void)tz;
    tv->tv_sec = (long)(us / 1000000ull);
    tv->tv_usec = (long)(us % 1000000ull);
    return 0;
}
int clock_gettime(int clk, struct gtimespec *ts)
{
    unsigned long long us = clk == 1 ? uno_time_us() : uno_time_wall_us();   /* 1 = MONOTONIC */
    ts->tv_sec = (long long)(us / 1000000ull);
    ts->tv_nsec = (long)(us % 1000000ull) * 1000;
    return 0;
}
unsigned sleep(unsigned s) { uno_task_sleep_ms(s * 1000u); return 0; }
int usleep(unsigned us) { uno_task_sleep_ms((us + 999u) / 1000u); return 0; }
char *getenv(const char *n) { (void)n; return 0; }
int read(int fd, void *b, unsigned n) { (void)fd; (void)b; (void)n; return -1; }

/* printf family: mingw's own names, onto the kernel's vsnprintf */
int __mingw_vsnprintf(char *b, size_t n, const char *f, va_list ap) { return vsnprintf(b, n, f, ap); }
int __mingw_vsprintf(char *b, const char *f, va_list ap) { return vsnprintf(b, (size_t)1 << 30, f, ap); }
int __mingw_snprintf(char *b, size_t n, const char *f, ...)
{ va_list ap; int r; va_start(ap, f); r = vsnprintf(b, n, f, ap); va_end(ap); return r; }
int __mingw_sprintf(char *b, const char *f, ...)
{ va_list ap; int r; va_start(ap, f); r = vsnprintf(b, (size_t)1 << 30, f, ap); va_end(ap); return r; }
double strtod(const char *s, char **e);
double __mingw_strtod(const char *s, char **e) { return strtod(s, e); }
float  __mingw_strtof(const char *s, char **e) { return (float)strtod(s, e); }

/* stdio: there is no console. stderr (the verbose terminate handler, a pure
 * virtual call) goes to the system log, one line at a time. */
typedef struct { int fd; } gFILE;
static gFILE g_std[3] = { {0}, {1}, {2} };
gFILE *__acrt_iob_func(unsigned i) { return &g_std[i < 3 ? i : 2]; }

/* A module that wants its own output (a test runner reading back a summary
 * line) sets this; every completed line is handed to it as well as logged. */
void (*uno_cxx_line_hook)(const char *line);

static char   g_line[256];
static size_t g_line_n;
static void line_put(char c)
{
    if (c == '\n' || g_line_n == sizeof g_line - 1) {
        g_line[g_line_n] = 0;
        if (g_line_n) {
            unolog(5, 6, "c++: %s", g_line);                 /* LOG_NOTICE, LF_APP */
            if (uno_cxx_line_hook) uno_cxx_line_hook(g_line);
        }
        g_line_n = 0;
        if (c == '\n') return;
    }
    g_line[g_line_n++] = c;
}
int fputc(int c, gFILE *f) { (void)f; line_put((char)c); return c; }
int fputs(const char *s, gFILE *f) { (void)f; while (*s) line_put(*s++); return 0; }
size_t fwrite(const void *p, size_t sz, size_t n, gFILE *f)
{
    const char *c = (const char *)p; size_t i;
    (void)f;
    for (i = 0; i < sz * n; i++) line_put(c[i]);
    return n;
}
int fflush(gFILE *f) { (void)f; return 0; }
static int out_v(const char *fmt, va_list ap)
{
    char b[1024];
    int n = vsnprintf(b, sizeof b, fmt, ap), i;
    for (i = 0; b[i]; i++) line_put(b[i]);
    return n;
}
int vfprintf(gFILE *f, const char *fmt, va_list ap) { (void)f; return out_v(fmt, ap); }
int vprintf(const char *fmt, va_list ap) { return out_v(fmt, ap); }
int fprintf(gFILE *f, const char *fmt, ...) { va_list ap; int r; (void)f; va_start(ap, fmt); r = out_v(fmt, ap); va_end(ap); return r; }
int printf(const char *fmt, ...) { va_list ap; int r; va_start(ap, fmt); r = out_v(fmt, ap); va_end(ap); return r; }
int __mingw_vfprintf(gFILE *f, const char *fmt, va_list ap) { (void)f; return out_v(fmt, ap); }
int __mingw_vprintf(const char *fmt, va_list ap) { return out_v(fmt, ap); }
int __mingw_fprintf(gFILE *f, const char *fmt, ...) { va_list ap; int r; (void)f; va_start(ap, fmt); r = out_v(fmt, ap); va_end(ap); return r; }
int __mingw_printf(const char *fmt, ...) { va_list ap; int r; va_start(ap, fmt); r = out_v(fmt, ap); va_end(ap); return r; }
int puts(const char *s) { while (*s) line_put(*s++); line_put('\n'); return 0; }
int putchar(int c) { line_put((char)c); return c; }
int write(int fd, const void *p, unsigned n) { fwrite(p, 1, n, &g_std[2]); (void)fd; return (int)n; }

/* ============================================================================
 * Startup and shutdown. The DLL entry the build names (-e uno_cxx_entry) runs
 * the static constructors once, then hands over to the app's own entry.
 * ========================================================================= */
typedef void (*cxx_fn)(void);
extern cxx_fn __CTOR_LIST__[];        /* ld's PE script: -1, ctors..., 0      */

#define CXX_ATEXIT 64
static struct { void (*fn)(void *); void *arg; } g_atexit[CXX_ATEXIT];
static int g_natexit, g_started;

int __cxa_atexit(void (*fn)(void *), void *arg, void *dso)
{
    (void)dso;
    if (g_natexit == CXX_ATEXIT) return -1;
    g_atexit[g_natexit].fn = fn; g_atexit[g_natexit].arg = arg; g_natexit++;
    return 0;
}
static void call0(void *f) { ((void (*)(void))f)(); }
int atexit(void (*fn)(void)) { return __cxa_atexit(call0, (void *)fn, 0); }

/* Static destructors, newest first. The shell does not unload a resident
 * module, so nothing calls this today; it is here for the loader that will. */
void uno_cxx_fini(void)
{
    while (g_natexit > 0) { g_natexit--; g_atexit[g_natexit].fn(g_atexit[g_natexit].arg); }
}

const void *uno_app_main(void *reserved);        /* the app's own entry    */

const void *uno_cxx_entry(void *reserved)
{
    if (!g_started) {
        size_t n = 0;
        g_started = 1;
        while (__CTOR_LIST__[n + 1]) n++;
        while (n) __CTOR_LIST__[n--]();           /* last first, as MinGW  */
    }
    return uno_app_main(reserved);
}
