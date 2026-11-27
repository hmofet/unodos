/*
 * VENDORED FILE - DO NOT EDIT HERE.
 *
 * UnoCode is developed at https://github.com/hmofet/unocode-desktop, in its core/ directory.
 * An edit made here is lost at the next sync, and until then it silently
 * forks the editor away from the tree the desktop builds are cut from.
 *
 * Change it there; bring it back with pc64/tools/sync_unocode.py.
 * See pc64/UNOCODE-UPSTREAM.md.
 */
/* ===========================================================================
 * uc_scm.h - what changed since the last commit, and the diff that answers it
 * (UCD-29).
 *
 * THE GUTTER USED TO LIE, CHEAPLY.  Before this, `uc_line_changed()` compared
 * line N of the buffer with line N of the snapshot taken when the file was
 * opened.  That is one string compare per visible line and it is wrong the
 * moment anything is INSERTED: every line below the insertion shifts by one,
 * compares unequal, and the gutter paints the rest of the file as modified.
 * A gutter that marks four hundred lines because you added one is not a
 * signal, and a reader learns to ignore it.  So the comparison here is a real
 * line diff, and the answer distinguishes the three things a reader wants:
 * this line is NEW, this line CHANGED, and lines were DELETED just here.
 *
 * THE BASELINE IS HEAD WHERE THERE IS A HEAD.  "Changed" means changed against
 * the last commit, not against whenever this window happened to open the file
 * - a file opened three days ago and saved twenty times has a clean local
 * snapshot and a large real diff, and it is the real diff that decides whether
 * you are ready to commit.  Where there is no git and no commit, the local
 * snapshot is still the baseline, exactly as before; what changes there is
 * only that the diff against it is now honest.
 *
 * GIT IS A CHILD PROCESS, NOT A LIBRARY.  Reading HEAD's copy of a file means
 * loose objects, packfiles, deltas, the index and zlib - thousands of lines to
 * reimplement, kept correct forever against a format we do not own, to arrive
 * at what `git` on the PATH already answers. So the editor asks git, through
 * the seam UCD-14 already built for the terminal. That also settles pc64 for
 * free: `uc_proc_available()` is 0 there, no child is ever started, and the
 * gutter falls back to the local snapshot rather than pretending.
 *
 * NOTHING HERE BLOCKS A FRAME.  The child is spawned, written to and drained
 * from uc_scm_tick(), one step per frame, the same discipline as UCD-47's
 * request and UCD-22's language server.  A `git` that hangs on a network
 * filesystem costs the gutter its marks, never the editor its frame.
 *
 * THE REQUEST CARRIES NO SHELL QUOTING.  Both platforms spawn through a shell
 * (`/bin/sh -c`, `cmd.exe /c`), and a file name reaching a shell is a file
 * name that can contain a space, a quote, a `$` or a `%`. So the command line
 * is the FIXED string `git cat-file --batch` and the path is written to the
 * child's STDIN, where no shell can see it. The reply is length-prefixed, so
 * it is also framed rather than sniffed - a file whose contents end mid-line,
 * or contain NULs, arrives intact.
 * ======================================================================== */
#ifndef UC_SCM_H
#define UC_SCM_H

/* A subsystem, not a platform seam, so it speaks the editor's own types and
 * takes unocode.h for them - UcDoc is a typedef of an anonymous struct and
 * cannot be forward-declared, the same reason uc_lsp.h does this.  The diff
 * itself is uc_diff.h, which deliberately knows about none of that. */
#include "unocode.h"
#include "uc_diff.h"

/* The UC_DIFF_* byte for every line of `d`'s CURRENT text, or NULL when there
 * is nothing to draw - no baseline, or git has not answered yet. `*n` receives
 * the length, which is uc_line_count(d).
 *
 * The WHOLE array rather than one line at a time, because the minimap marks
 * every changed line in the file and not just the forty on screen: a per-line
 * call that has to find the document first turns that into a lookup per line
 * of the file, per frame. Valid until the next edit or the next uc_scm_ call. */
const unsigned char *uc_scm_flags(UcDoc *d, int *n);

/* 1 when this document's baseline came from git HEAD rather than from the
 * local open/save snapshot. A bar in the gutter looks the same either way, so
 * this is how anything explaining what "changed" means finds out which it is. */
int uc_scm_tracked(UcDoc *d);

/* Forget and recompute. With a document: its DIFF only, because a save
 * replaces the local snapshot an untracked file is compared against and does
 * not move HEAD. With NULL: everything, baselines included, which is what a
 * commit, a checkout or a rebase outside the editor calls for - and until file
 * watching lands (UCD-41) nothing tells us one happened. */
void uc_scm_invalidate(UcDoc *d);

/* The baseline itself - the index's copy of this file, or the local snapshot
 * where there is no index - for a caller that has to SHOW it rather than just
 * know which lines differ (UCD-30). NULL when there is none yet. Valid until
 * the next edit or the next uc_scm_ call. */
const char *uc_scm_base(UcDoc *d, int *len);

/* Put one hunk of `d` into the index, leaving the rest of the file's staged
 * state alone (UCD-30). 1 if it was started - it is asynchronous, and what
 * confirms it is the baseline coming back changed, since git's own index
 * writers report success whether or not they did anything.
 *
 * 0 means it was not even attempted: no git, no index copy of this file, or
 * one already in flight for it. */
int uc_scm_stage_hunk(UcDoc *d, const UcDiffHunk *h);

/* 1 while a git child is running, so a view can say so rather than looking
 * like it ignored the click. */
int uc_scm_busy(void);

/* ---- the repository, as a whole (UCD-31) ----------------------------------
 *
 * Everything here runs from the repository ROOT, which is learned once from
 * git. That is not tidiness: `git status` reports paths relative to the root,
 * `git update-index --stdin` resolves them against the WORKING DIRECTORY, and
 * both no-op in silence when handed the other kind. Run from the root, the two
 * conventions coincide.
 */

/* One changed file, as `git status --porcelain` reports it: `x` is the INDEX
 * side and `y` the WORKING TREE side, each a git status letter or ' '. A file
 * can be in both at once - staged edits plus newer unstaged ones. */
typedef struct { char path[UC_FULL_MAX]; char x, y; } UcScmEntry;

#define UC_SCM_ENTRIES 256

/* Re-read the branch and the changed-file list. Cheap to call - it queues,
 * and the answers arrive over the next frames. */
void uc_scm_status_refresh(void);

int   uc_scm_repo(void);              /* 1 when the workspace is in a repository */
const char *uc_scm_branch_name(void); /* "" when there is none                   */
const char *uc_scm_message(void);     /* the last thing git said, for the panel  */
int   uc_scm_changes(void);
const UcScmEntry *uc_scm_change(int i);

void uc_scm_stage_file(int i);
void uc_scm_unstage_file(int i);
void uc_scm_commit(const char *msg);
void uc_scm_push(void);
void uc_scm_pull(void);

/* One step of whatever child is running. Cheap and reentrant; call it once
 * per frame from uc_frame(). */
void uc_scm_tick(void);

/* Kill any running child. Called on shutdown. */
void uc_scm_shutdown(void);

#endif /* UC_SCM_H */
