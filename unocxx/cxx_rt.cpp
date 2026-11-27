// unocxx/cxx_rt.cpp - the C++ half of the module runtime.
//
// UnoDOS C++ modules are built with -fno-exceptions (unocxx/README.md). The
// standard library's prebuilt code still THROWS: a vector that cannot grow
// calls std::__throw_length_error, an at() past the end calls
// std::__throw_out_of_range_fmt. Both normally end in the unwinder, which a
// module does not have. Here every one of those ends in uno_mod_fail(): the
// shell closes the module's windows, reaps its tasks, says why, and the
// machine carries on. That is what an uncaught exception does to a desktop
// program too.
//
// The throw family below replaces libstdc++'s functexcept.o as a WHOLE (every
// name it defines), so the linker never pulls that member and its references
// to __cxa_throw never appear. Throws elsewhere in the library (system_error,
// bad_function_call, ...) still reach __cxa_throw; they end in the unwinder
// stubs at the bottom, which fail the module naming the exception's type.

#include <cstddef>
#include <cstdarg>
#include <new>

extern "C" {
void *malloc(std::size_t);
void  free(void *);
int   vsnprintf(char *, std::size_t, const char *, std::va_list);
int   snprintf(char *, std::size_t, const char *, ...);
[[noreturn]] void uno_mod_fail(const char *why);
void  uno_task_checkpoint(void);
}

// ---- allocation -------------------------------------------------------------
// Out of memory is a module failure, not a null return the code was never
// written to check (it was compiled to expect an exception instead).
//
// Every allocation is also a YIELD POINT for a std::thread (a task) whose
// slice is spent. A task only gives the processor back where it yields, and
// C++ written for real threads does not yield: it computes. But that code was
// already written to be interrupted anywhere, by a preemptive scheduler, so
// pausing it at an allocation is always safe - and C++ that works for a while
// allocates often. On the main flow, and inside its slice, this is one clock
// read. Without it a long computation in a thread froze the desktop (and the
// debug build's watchdog reset the machine) until it finished.
static void *cxx_alloc(std::size_t n)
{
    uno_task_checkpoint();
    void *p = malloc(n ? n : 1);
    if (!p) {
        char m[80];
        snprintf(m, sizeof m, "out of memory (asked for %llu bytes)", (unsigned long long)n);
        uno_mod_fail(m);
    }
    return p;
}

// Over-aligned new: malloc gives 16. Keep the raw pointer just below the
// aligned block so delete can find it.
static void *cxx_alloc_aligned(std::size_t n, std::size_t al)
{
    if (al <= 16) return cxx_alloc(n);
    unsigned char *raw = (unsigned char *)cxx_alloc(n + al + sizeof(void *));
    std::size_t p = ((std::size_t)raw + sizeof(void *) + al - 1) & ~(al - 1);
    ((void **)p)[-1] = raw;
    return (void *)p;
}
static void cxx_free_aligned(void *p, std::size_t al)
{
    if (!p) return;
    if (al <= 16) free(p); else free(((void **)p)[-1]);
}

void *operator new(std::size_t n)                            { return cxx_alloc(n); }
void *operator new[](std::size_t n)                          { return cxx_alloc(n); }
void *operator new(std::size_t n, const std::nothrow_t &) noexcept   { return malloc(n ? n : 1); }
void *operator new[](std::size_t n, const std::nothrow_t &) noexcept { return malloc(n ? n : 1); }
void  operator delete(void *p) noexcept                      { free(p); }
void  operator delete[](void *p) noexcept                    { free(p); }
void  operator delete(void *p, std::size_t) noexcept         { free(p); }
void  operator delete[](void *p, std::size_t) noexcept       { free(p); }
void  operator delete(void *p, const std::nothrow_t &) noexcept   { free(p); }
void  operator delete[](void *p, const std::nothrow_t &) noexcept { free(p); }

void *operator new(std::size_t n, std::align_val_t a)        { return cxx_alloc_aligned(n, (std::size_t)a); }
void *operator new[](std::size_t n, std::align_val_t a)      { return cxx_alloc_aligned(n, (std::size_t)a); }
void *operator new(std::size_t n, std::align_val_t a, const std::nothrow_t &) noexcept
{ return cxx_alloc_aligned(n, (std::size_t)a); }
void *operator new[](std::size_t n, std::align_val_t a, const std::nothrow_t &) noexcept
{ return cxx_alloc_aligned(n, (std::size_t)a); }
void  operator delete(void *p, std::align_val_t a) noexcept   { cxx_free_aligned(p, (std::size_t)a); }
void  operator delete[](void *p, std::align_val_t a) noexcept { cxx_free_aligned(p, (std::size_t)a); }
void  operator delete(void *p, std::size_t, std::align_val_t a) noexcept   { cxx_free_aligned(p, (std::size_t)a); }
void  operator delete[](void *p, std::size_t, std::align_val_t a) noexcept { cxx_free_aligned(p, (std::size_t)a); }
void  operator delete(void *p, std::align_val_t a, const std::nothrow_t &) noexcept   { cxx_free_aligned(p, (std::size_t)a); }
void  operator delete[](void *p, std::align_val_t a, const std::nothrow_t &) noexcept { cxx_free_aligned(p, (std::size_t)a); }

// ---- the throw family (all of functexcept.o) --------------------------------
[[noreturn]] static void fail2(const char *what, const char *detail)
{
    char m[192];
    if (detail && *detail) snprintf(m, sizeof m, "%s: %s", what, detail);
    else snprintf(m, sizeof m, "%s", what);
    uno_mod_fail(m);
}

namespace std {
[[noreturn]] void __throw_bad_exception()             { fail2("std::bad_exception", 0); }
[[noreturn]] void __throw_bad_alloc()                 { fail2("std::bad_alloc", "out of memory"); }
[[noreturn]] void __throw_bad_array_new_length()      { fail2("std::bad_array_new_length", 0); }
[[noreturn]] void __throw_bad_cast()                  { fail2("std::bad_cast", 0); }
[[noreturn]] void __throw_bad_typeid()                { fail2("std::bad_typeid", 0); }
[[noreturn]] void __throw_logic_error(const char *s)      { fail2("std::logic_error", s); }
[[noreturn]] void __throw_domain_error(const char *s)     { fail2("std::domain_error", s); }
[[noreturn]] void __throw_invalid_argument(const char *s) { fail2("std::invalid_argument", s); }
[[noreturn]] void __throw_length_error(const char *s)     { fail2("std::length_error", s); }
[[noreturn]] void __throw_out_of_range(const char *s)     { fail2("std::out_of_range", s); }
[[noreturn]] void __throw_runtime_error(const char *s)    { fail2("std::runtime_error", s); }
[[noreturn]] void __throw_range_error(const char *s)      { fail2("std::range_error", s); }
[[noreturn]] void __throw_overflow_error(const char *s)   { fail2("std::overflow_error", s); }
[[noreturn]] void __throw_underflow_error(const char *s)  { fail2("std::underflow_error", s); }
[[noreturn]] void __throw_out_of_range_fmt(const char *fmt, ...)
{
    // libstdc++'s own format language is printf's %s/%lu/%zu subset
    char d[160];
    std::va_list ap;
    va_start(ap, fmt);
    vsnprintf(d, sizeof d, fmt, ap);
    va_end(ap);
    fail2("std::out_of_range", d);
}
} // namespace std

// ---- what is left of the unwinder ---------------------------------------------
// A throw that is not one of the above (system_error from a lock, a bad
// std::function call, ...) has been allocated and handed to the unwinder by
// __cxa_throw. Name its type and fail. The object layout is the Itanium ABI's:
// the _Unwind_Exception is the LAST member of the __cxa_exception header, and
// the header's second pointer is the std::type_info*. A type_info's name is
// its second pointer-sized field.
struct uno_unwind_exc { unsigned long long cls; void (*cleanup)(int, void *); unsigned long long priv[6]; };

extern "C" {
[[noreturn]] int _Unwind_RaiseException(void *e)
{
    // __cxa_exception (GCC's unwind-cxx.h, LP64): exceptionType,
    // exceptionDestructor, unexpectedHandler, terminateHandler,
    // nextException, handlerCount + handlerSwitchValue, actionRecord,
    // languageSpecificData, catchTemp, adjustedPtr = 0x50 bytes, then the
    // _Unwind_Exception `e` points at. S-CXX-06 checks this offset by
    // throwing a known type.
    const char *name = 0;
    if (e) {
        void **ti = *(void ***)((char *)e - 0x50);       // exceptionType
        if (ti) name = (const char *)ti[1];
    }
    fail2("uncaught C++ exception", name ? name : "?");
}
[[noreturn]] void _Unwind_Resume(void *)                  { uno_mod_fail("C++ unwind (_Unwind_Resume)"); }
[[noreturn]] int  _Unwind_Resume_or_Rethrow(void *)       { uno_mod_fail("C++ rethrow"); }
void _Unwind_DeleteException(void *) { }
unsigned long long _Unwind_GetDataRelBase(void *)          { return 0; }
unsigned long long _Unwind_GetTextRelBase(void *)          { return 0; }
unsigned long long _Unwind_GetRegionStart(void *)          { return 0; }
unsigned long long _Unwind_GetIPInfo(void *, int *b)       { if (b) *b = 0; return 0; }
void *_Unwind_GetLanguageSpecificData(void *)              { return 0; }
void _Unwind_SetGR(void *, int, unsigned long long) { }
void _Unwind_SetIP(void *, unsigned long long) { }
// The SEH personality's entry point. Nothing dispatches Windows exceptions on
// UnoDOS, so nothing calls it; it exists because .xdata names it.
int _GCC_specific_handler(void *, void *, void *, void *, void *) { return 1; }  // ContinueSearch
}
