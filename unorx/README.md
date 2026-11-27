# unorx: the system's regular expressions

One regex engine for the whole OS, exported from the kernel
(`uno_rx.h`: `uno_rx_compile`, `uno_rx_exec`, `uno_rx_free`,
`uno_rx_ngroups`). UnoCode's grammars and Find & Replace use it, Mammoth's
search uses it, and a `RegExp` for unojs would sit on it too. Decided by arin
on 2026-11-27 (`docs/MAMMOTH-PORT-PLAN.md` 4.8, decision 3).

## Where the engine lives

It is UnoCode's `uc_rx.c`, canonical in
[hmofet/unocode-desktop](https://github.com/hmofet/unocode-desktop) (`core/`)
and vendored here at `pc64/unocode/uc_rx.c` like the rest of the editor
(`pc64/UNOCODE-UPSTREAM.md`). It is not a copy: the kernel compiles that
vendored file, and `UNOCODE.UNO` no longer carries its own; it imports the
engine's `uc_rx_*` names from the kernel. A fix to the engine goes upstream and
arrives with the next UnoCode sync, once, for everyone.

Upstream gave the engine a header of its own (`uc_rx.h`, no UnoCode types)
and a third outcome for a search (`uc_rx_exec_ex`) so it could live here.

## What it is

A bytecode compiler and an iterative backtracking matcher with a bounded
backtrack stack and a step budget. Byte-oriented: UTF-8 passes through, `.`
matches a byte, and case folding is ASCII only. The syntax is in
`pc64/unocode/uc_rx.h`: classes, anchors, greedy and lazy quantifiers,
groups and named groups, backreferences, all four lookarounds, `(?i)`.

**The step budget is an outcome.** `uno_rx_exec` returns `UNO_RX_GAVEUP` when
a pattern would backtrack past its budget (`(a+)+b` against forty `a`s). A
grammar can treat that as no match; a search tool must not, or a file looks
like it has no matches when the search simply did not finish.

## Rules for callers

- `uno_rx_exec` does not yield and is not re-entrant while it runs. Between two
  calls anything goes, so several tasks may each use the engine.
- Compile once, run many: compiling is the expensive half.
- A pattern from a user can be anything: check the compile error, and handle
  `UNO_RX_GAVEUP`.

## Checks

`sh pc64/unocode/tools/test.sh` (in the merge gate) runs the engine's own
tests, give-up included. SPECTEST `S-RX` calls it through the kernel exports.
