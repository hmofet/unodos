// apps/cxxdemo.cpp - the C++ sample module (APPS\CXXDEMO.UNO).
//
// The gate for unocxx (../../unocxx/README.md): if C++ on UnoDOS breaks, it
// breaks HERE, in a module small enough to read, and not in the first big C++
// program somebody ports. It exercises what a real port leans on - containers,
// strings, RTTI, std::function, threads, mutexes, condition variables,
// thread_local, std::call_once, static constructors, std::chrono, <random>,
// float formatting, wide-character case mapping - and lists the result in its
// window. SPECTEST (S-CXX in ../SPEC.md) builds the window and reads it.
//
// Four keys make it fail on purpose, one per way a C++ module can die:
//   f   std::vector::at past the end   (the library's own __throw_*)
//   x   calling an empty std::function (a real throw, reaching the unwinder)
//   n   new of 1 TB                    (out of memory)
//   t   a std::thread that calls abort (a failure inside a task)
// Each closes the window and leaves a notice naming the reason; the desktop
// stays up. That is uno_modfail.h's contract, demonstrated.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

extern "C" {
#include "uno_uuiapp.h"
#include "uno_appdesc.h"
}

UNO_APP_DESC("id: cxxdemo\n"
             "name: C++ Demo\n"
             "short: C++\n"
             "icon: tools\n"
             "cat: tools\n"
             "rank: 90\n"
             "min: 360x260\n");

// ---- a static constructor: must have run before the entry returned --------
static int g_ctor_ran;
struct CtorProbe { CtorProbe() { g_ctor_ran = 42; } };
static CtorProbe g_ctor_probe;
static std::vector<int> g_static_vec = {3, 1, 2};      // a library object too

// ---- RTTI ------------------------------------------------------------------
struct Shape { virtual ~Shape() {} virtual int sides() const { return 0; } };
struct Tri : Shape { int sides() const override { return 3; } };
struct Sq  : Shape { int sides() const override { return 4; } };

// ---- the checks --------------------------------------------------------------
struct Check { const char *name; bool ok; };
static std::vector<Check> g_checks;
static std::string g_summary;
static std::vector<std::string> g_lines;

static void check(const char *name, bool ok) { g_checks.push_back({name, ok}); }

static thread_local int t_slot = 7;

static void run_checks()
{
    g_checks.clear();

    check("static constructors ran", g_ctor_ran == 42 && g_static_vec.size() == 3);

    {   std::vector<std::string> v{"pear", "apple", "fig"};
        std::sort(v.begin(), v.end());
        std::unordered_map<std::string, int> m;
        for (auto &s : v) m[s] = (int)s.size();
        std::string joined;
        for (auto &s : v) joined += s + ",";
        check("vector, string, sort, unordered_map",
              joined == "apple,fig,pear," && m["apple"] == 5 && m.size() == 3); }

    {   std::u16string u = u"Mammoth";
        u += u'!';
        check("u16string", u.size() == 8 && u[7] == u'!'); }

    {   std::vector<std::shared_ptr<Shape>> s{std::make_shared<Tri>(), std::make_shared<Sq>()};
        auto sq = std::dynamic_pointer_cast<Sq>(s[1]);
        auto no = std::dynamic_pointer_cast<Sq>(s[0]);
        check("shared_ptr + dynamic_pointer_cast (RTTI)", sq && !no && sq->sides() == 4); }

    {   int base = 10;
        std::function<int(int)> f = [&](int x) { return x * 2 + base; };
        check("std::function + lambda", f(5) == 20); }

    {   // two flows add 500 each under one mutex, yielding INSIDE the critical
        // section: without a real lock across a yield, updates are lost
        std::mutex mu;
        long counter = 0;
        auto work = [&] {
            for (int i = 0; i < 500; i++) {
                std::lock_guard<std::mutex> g(mu);
                long c = counter;
                std::this_thread::yield();
                counter = c + 1;
            }
        };
        std::thread t(work);
        work();
        t.join();
        check("std::thread + std::mutex across a yield", counter == 1000); }

    {   std::mutex mu; std::condition_variable cv;
        bool ready = false; int got = 0;
        std::thread t([&] {
            std::unique_lock<std::mutex> l(mu);
            cv.wait(l, [&] { return ready; });
            got = 99;
        });
        { std::lock_guard<std::mutex> g(mu); ready = true; }
        cv.notify_all();
        t.join();
        check("condition_variable", got == 99); }

    {   std::atomic<bool> stop{false}; std::atomic<int> spins{0};
        std::thread t([&] { while (!stop) { spins++; std::this_thread::yield(); } });
        while (spins < 3) std::this_thread::yield();
        stop = true;
        t.join();
        check("std::atomic cancellation", spins >= 3); }

    {   int seen = -1;
        t_slot = 1;
        std::thread t([&] { seen = t_slot; t_slot = 2; });
        t.join();
        check("thread_local is per thread", seen == 7 && t_slot == 1); }

    {   static std::once_flag once; int calls = 0;
        for (int i = 0; i < 3; i++) std::call_once(once, [&] { calls++; });
        check("std::call_once", calls == 1); }

    {   auto t0 = std::chrono::steady_clock::now();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                      std::chrono::steady_clock::now() - t0).count();
        check("steady_clock + sleep_for", us >= 4000 && us < 2000000); }

    {   std::mt19937_64 rng(42);
        // the first output for seed 42 is fixed by the standard's definition
        check("mt19937_64", rng() == 13930160852258120406ull); }

    {   char b[64];
        std::snprintf(b, sizeof b, "%.2f %g %e", 3.14159, 0.0001, 12345.678);
        check("float formatting", std::to_string(3.25) == "3.250000" &&
              std::string(b) == "3.14 0.0001 1.234568e+04"); }

    {   check("wide-character case", std::towlower(L'Ä') == L'ä' &&
              std::towupper(L'ж') == L'Ж' && std::iswalpha(L'é') &&
              !std::iswalpha(L'!')); }

    {   double d = std::strtod("2.5e3", nullptr);
        check("strtod", d == 2500.0); }

    int pass = 0;
    for (auto &c : g_checks) pass += c.ok;
    char s[96];
    std::snprintf(s, sizeof s, "C++ runtime: %d of %d checks passed",
                  pass, (int)g_checks.size());
    g_summary = s;
    g_lines.clear();
    for (auto &c : g_checks)
        g_lines.push_back(std::string(c.ok ? "  ok    " : "  FAIL  ") + c.name);
}

// ---- deliberate failures (keys f, x, n, t) -----------------------------------
static std::vector<int> g_small{1, 2, 3};
static std::function<void()> g_empty;
static char *volatile g_sink;       // keeps the 1 TB new from being elided

static int fail_now(int which)
{
    switch (which) {
    case 'f': return g_small.at(100);                         // out_of_range
    case 'x': g_empty(); return 0;                            // bad_function_call
    case 'n': { volatile std::size_t big = (std::size_t)1 << 40;
                g_sink = new char[big]; return 1; }           // out of memory
    case 't': { std::thread([] { std::abort(); }).detach(); return 1; }
    }
    return 0;
}

// ---- the window ---------------------------------------------------------------
static void cd_build(unoui_window *w)
{
    run_checks();
    unoui_window_init(w, "C++ Demo", 70, 50, 420, 60 + 16 * (int)g_lines.size());
    unoui_add_label(w, 8, 8, g_summary.c_str());
    int y = 30;
    for (auto &l : g_lines) { unoui_add_label(w, 8, y, l.c_str()); y += 16; }
}

static int cd_key(int uni, int scan, int ctrl)
{
    (void)scan; (void)ctrl;
    if (uni == 'f' || uni == 'x' || uni == 'n' || uni == 't') { fail_now(uni); return 1; }
    return 0;
}

static const UnoUuiApp kCxxDemo = {
    UNO_UUIAPP_ABI, "C++ Demo",
    cd_build, nullptr, cd_key, nullptr, nullptr, nullptr, nullptr
};

extern "C" const UnoUuiApp *uno_app_main(void *reserved)
{
    (void)reserved;
    return &kCxxDemo;
}
