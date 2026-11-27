# Mammoth on UnoDOS

Mammoth is a text editor for very large files (hundreds of gigabytes on its
desktop builds). It is a separate project, in a private repository
(hmofet/mammoth): **none of its source is in this tree.** UnoDOS builds it as
`APPS\MAMMOTH.UNO` from a Mammoth checkout when one is named:

```sh
MAMMOTH_SRC=/path/to/mammoth ./build.sh            # or with UNO_DEBUG=1
```

Without `MAMMOTH_SRC` the image simply has no Mammoth. The plan that brought it
here is `docs/MAMMOTH-PORT-PLAN.md`; its section 5 said UnoDOS would carry a
generated copy of the source under `pc64/mammoth/`. That has NOT been done,
because copying a private, unlicensed project into this public repository would
publish it. It is a decision for the project's owner; until it is made, the
build takes the source from outside.

## What it is made of

Everything Mammoth needed that UnoDOS lacked was built as UnoDOS features
first, so other programs have them too:

| Mammoth needs | UnoDOS gives it | Where |
|---|---|---|
| a background thread for indexing, mutexes, condition variables | tasks | `unosched/README.md` |
| C++17 and its standard library | C++ modules | `unocxx/README.md` |
| an allocation failure or bad index not taking the machine down | module failure | `uno_modfail.h` |
| 64-bit positional file I/O, replace while open, long names | files by handle | `STORAGE.md` |
| room to work | the heap's share of the machine's memory | `uefi_main.c` heap_reserve |
| regular expressions | unorx | `../unorx/README.md` |
| Open, Save As, a clipboard | shell services | `uno_filedlg.h` |

On Mammoth's side (its own repository): `core/platform_unodos.cpp` (its file
layer over UnoDOS's handles), `core/regex_unodos.cpp` (its regex interface over
unorx), and `unodos/app.cpp`, the front end: one canvas over the editing
surface its Linux and macOS front ends share (`ui/editor_view`).

## What the UnoDOS front end does

Documents in tabs; New, Open, Save, Save As, Close; find with match case, whole
word and regex, find again (F3, Shift+F3), replace, replace all; go to line;
wrap; undo and redo; cut, copy and paste through the system clipboard; a line
number gutter, a scroll bar, a status line with the caret position, the line
count (while the background index counts it) and the encoding. Saving a big
file, and searching or replacing across one, run on a task with their progress
in the status line; Esc cancels.

## Limits on UnoDOS

- **Files up to 4 GiB - 1 byte**, FAT32's limit, until exFAT lands (plan
  step 5). Every offset is already 64-bit.
- **Regex is the system engine's dialect**: byte-oriented, so `.` matches one
  byte of a non-ASCII character (a match is widened back to whole characters),
  and case-insensitive matching folds ASCII only. A pattern that backtracks
  without end is reported as "too complex" for the lines it gave up on, never
  as "not found". Literal (non-regex) search is Mammoth's own and folds
  Latin-1, Greek and Cyrillic.
- **Not here** (as on Mammoth's Linux and macOS builds): CSV tools, multiple
  selection, folding, printing, plug-ins, language servers, AI commands,
  self-update. Typing is ASCII, as UnoDOS's keyboard path is.
- **Ctrl+W closes the window**, not a tab: the shell takes that chord. Use
  Close.

## How it is checked

- SPECTEST `S-MAM` (every gate run when built with `MAMMOTH_SRC`):
  `MAMTEST.UNO` runs Mammoth's own engine checks, the same 667 core and 1499
  tools checks its desktop builds run, on the booted machine.
- `python3 tools/mammoth_urc.py [--big-mb N]`: the editor driven over URC
  like a person would (S-MAM-04): type and Save As through the dialog; open a
  file past 2 GiB, edit both ends, save, and byte-compare it pulled back out of
  the disk image; `fsck.vfat` on the volume.
