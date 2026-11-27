#!/usr/bin/env python3
"""cxx_urc - a C++ module that fails takes its window down, not the desktop.

    UNO_DEBUG=1 ./build.sh && python3 tools/cxx_urc.py

S-CXX in SPECTEST proves the failure path at the kernel level (the guard, the
queue, the culprit). This is S-CXX-11, the part only the running shell shows:
open APPS\\CXXDEMO.UNO by id, make it fail (key `f`: vector::at past the end),
and check that the machine still answers, that the app's window is still there
(it is now the notice naming the reason), that closing the notice and opening
the app again brings up a working fresh copy, and that a failure inside one of
its threads (key `t`) is handled the same way on the next frame.

Screenshots go to shots/cxx_*.png: the notice text is pixels, not something
`probe` reports, so look at cxx_failed.png to see the reason on screen.
"""
import os, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from urcui import UrcUi                                   # noqa: E402

TITLE = "C++ Demo"
fails = []


def check(cond, what):
    print(("  ok   " if cond else "  FAIL ") + what)
    if not cond:
        fails.append(what)


def has_window(ui):
    return any(t.startswith(TITLE) for t in ui.windows())


with UrcUi() as ui:
    ui.launch_id("cxxdemo", settle=6.0)
    check(has_window(ui), "CXXDEMO opened a window titled '%s'" % TITLE)
    ui.shot("cxx_open")

    ui.key(ord("f"), settle=3.0)
    check(ui.alive(), "the machine answers after the module failed on the main flow")
    check(has_window(ui), "the app's window is still up (as the failure notice)")
    ui.shot("cxx_failed")

    ui.link.command("close", timeout=10)                  # close the notice
    time.sleep(1.0)
    check(not has_window(ui), "the notice closed")
    ui.launch_id("cxxdemo", settle=6.0)
    check(has_window(ui), "opening the app again loads a fresh copy")
    ui.shot("cxx_reopened")

    ui.key(ord("t"), settle=4.0)
    check(ui.alive(), "the machine answers after a failure inside the module's thread")
    check(has_window(ui), "the window became the notice on a later frame")
    ui.shot("cxx_task_failed")

print("\n%d checks failed" % len(fails))
sys.exit(1 if fails else 0)
