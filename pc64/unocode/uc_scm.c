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
 * uc_scm.c - the git baseline, the per-document diff the gutter reads, and
 * the queue every git invocation goes through (UCD-29, UCD-30).
 *
 * See uc_scm.h for the decisions; uc_diff.c is the algorithm.
 * ======================================================================== */
#include "unocode.h"
#include "uc_scm.h"
#include "uc_proc.h"

/* ---- what is known about each file ---------------------------------------- */

enum { F_NEW = 0, F_ASKING, F_READY };

typedef struct {
    int   used;
    int   vol;
    char  dir[UC_PATH_MAX], name[UC_NAME_MAX];
    int   state;
    int   tracked;                 /* the baseline came from the index      */
    char *base; int baselen;       /* the index's bytes, ours to free       */
    unsigned char *flag; int nflag;
    /* Where git says this file is and what it says its mode is - both from
     * git itself, never assembled here.  See job_ls() for why that matters. */
    char  gpath[UC_FULL_MAX];      /* path relative to the REPOSITORY root  */
    char  gmode[8];
    /* Staging in flight: the content the index should end up holding, and the
     * blob id once git has written it. */
    char *pend; int pendlen;
    char  pendsha[48];
    /* What the flags were computed FROM.  The document's revision alone is
     * not enough: an untracked file is compared against the local snapshot,
     * and that is replaced under us on every save. */
    int         diff_valid;
    unsigned    diff_rev;
    const char *diff_base;
    int         diff_baselen;
    unsigned long touched, birth;
} ScmFile;

#define UC_SCM_FILES 24
static ScmFile g_f[UC_SCM_FILES];
static unsigned long g_clock;

static void file_drop_diff(ScmFile *f)
{
    free(f->flag);
    f->flag = 0;
    f->nflag = 0;
    f->diff_valid = 0;
}

static void file_drop_pend(ScmFile *f)
{
    free(f->pend);
    f->pend = 0;
    f->pendlen = 0;
    f->pendsha[0] = 0;
}

static void file_drop(ScmFile *f)
{
    file_drop_diff(f);
    file_drop_pend(f);
    free(f->base);
    memset(f, 0, sizeof *f);
}

/* Documents are addressed by PATH here, never by UcDoc *: they live in a
 * shifting array and are closed while something still refers to them, which
 * is the same reason UCD-26's navigation history keeps paths. */
static ScmFile *file_find(UcDoc *d, int make)
{
    ScmFile *lru = 0;
    int i;
    if (!d || d->vol < 0 || !d->name[0]) return 0;
    for (i = 0; i < UC_SCM_FILES; i++) {
        ScmFile *f = &g_f[i];
        if (f->used && f->vol == d->vol && !strcmp(f->dir, d->dir) &&
            !strcmp(f->name, d->name)) {
            f->touched = ++g_clock;
            return f;
        }
    }
    if (!make) return 0;
    for (i = 0; i < UC_SCM_FILES; i++) {
        if (!g_f[i].used) { lru = &g_f[i]; break; }
        if (!lru || g_f[i].touched < lru->touched) lru = &g_f[i];
    }
    if (!lru) return 0;
    if (lru->used) file_drop(lru);
    lru->used = 1;
    lru->vol = d->vol;
    uc_scpy(lru->dir, d->dir, (int)sizeof lru->dir);
    uc_scpy(lru->name, d->name, (int)sizeof lru->name);
    lru->state = F_NEW;
    lru->touched = lru->birth = ++g_clock;
    return lru;
}

static int file_index(ScmFile *f) { return (int)(f - g_f); }

/* ---- the git queue ---------------------------------------------------------
 *
 * EVERY COMMAND LINE HERE IS A FIXED STRING.  Both platforms spawn through a
 * shell (`/bin/sh -c`, `cmd.exe /c`), so a file name, a blob id or a commit
 * message reaching one is a shell parsing it - and a file name may contain a
 * space, a quote, a `$` or a `%`.  So the variable half of every request is
 * written to the child's STDIN, and the argument half never varies.  That is
 * also why `git commit -F -` and `git hash-object --stdin` are the spellings
 * chosen below rather than the ones that take the value as an argument.
 *
 * ONE AT A TIME.  Opening a folder can queue twenty files, and twenty
 * concurrent gits is a worse citizen than one after another on a machine that
 * is also compiling something.
 */
enum { J_BASE = 0, J_LS, J_HASH, J_UPDIDX,
       /* the repository-wide half (UCD-31) */
       J_TOPLEVEL, J_BRANCH, J_STATUS, J_ADD, J_LSTREE, J_RMIDX,
       J_COMMIT, J_PUSH, J_PULL };

static const char *job_cmd(int kind)
{
    switch (kind) {
    /* --batch, so the path goes on stdin.  It also means the child does NOT
     * exit on its own, which is what job_ready() is for. */
    case J_BASE:   return "git cat-file --batch";
    /* --full-name so git computes the repository-root-relative path.  See
     * done_ls(). */
    case J_LS:     return "git ls-files -s --full-name .";
    case J_HASH:   return "git hash-object -w --stdin";
    case J_UPDIDX: return "git update-index -z --index-info";
    case J_TOPLEVEL: return "git rev-parse --show-toplevel";
    /* --show-current rather than `rev-parse --abbrev-ref HEAD`, which on a
     * repository with no commit yet exits 128 with a fatal on stderr and the
     * useless word "HEAD" on stdout. */
    case J_BRANCH: return "git branch --show-current";
    case J_STATUS: return "git status --porcelain -z -uall";
    /* PATHS ON STDIN ARE RELATIVE TO THE WORKING DIRECTORY HERE - the exact
     * opposite of --index-info on the same command, which resolves against the
     * repository root, and both of them no-op silently when handed the other
     * kind. Every repository-wide job below is therefore run from the
     * repository ROOT, where the two conventions coincide and where the paths
     * `git status` reports can be handed straight back. */
    case J_ADD:    return "git update-index --add --remove -z --stdin";
    case J_LSTREE: return "git ls-tree -r -z HEAD";
    case J_RMIDX:  return "git update-index --force-remove -z --stdin";
    case J_COMMIT: return "git commit -q -F -";
    case J_PUSH:   return "git push";
    /* --ff-only: a pull that can only fast-forward either works or stops. A
     * merge started by a button, in an editor with no conflict resolution,
     * would leave a repository half-merged and nothing here to finish it. */
    case J_PULL:   return "git pull --ff-only";
    }
    return "git --version";
}

typedef struct {
    int  used, kind, fidx;
    unsigned long fbirth;
    char cwd[UC_FULL_MAX];
    char *in; int inlen;
} ScmReq;

#define UC_SCM_QUEUE 12
static ScmReq   g_q[UC_SCM_QUEUE];
static ScmReq   g_cur;
static uc_proc *g_p;
static int      g_inat;
static int      g_in_done;
static char    *g_out;
static int      g_outlen, g_outcap;
static unsigned long g_started;

#define UC_SCM_TIMEOUT_MS 8000

static int out_reserve(int need)
{
    char *p;
    if (need <= g_outcap) return 1;
    if (need < 8192) need = 8192;
    p = (char *)realloc(g_out, (unsigned long)need);
    if (!p) return 0;
    g_out = p;
    g_outcap = need;
    return 1;
}

/* Queue one invocation.  `in` is copied. */
static int job_queue(int kind, ScmFile *f, const char *cwd,
                     const char *in, int inlen)
{
    int i;
    for (i = 0; i < UC_SCM_QUEUE; i++) if (!g_q[i].used) break;
    if (i == UC_SCM_QUEUE) return 0;
    memset(&g_q[i], 0, sizeof g_q[i]);
    g_q[i].used = 1;
    g_q[i].kind = kind;
    g_q[i].fidx = f ? file_index(f) : -1;
    g_q[i].fbirth = f ? f->birth : 0;
    uc_scpy(g_q[i].cwd, cwd ? cwd : "", (int)sizeof g_q[i].cwd);
    if (in && inlen > 0) {
        g_q[i].in = (char *)malloc((unsigned long)inlen);
        if (g_q[i].in) {
            memcpy(g_q[i].in, in, (unsigned long)inlen);
            g_q[i].inlen = inlen;
        }
    }
    return 1;
}

/* The file this request was made for, or NULL if it has been recycled since -
 * the birth stamp is what catches an LRU slot reused by another file while a
 * child was still running for the old one. */
static ScmFile *req_file(ScmReq *r)
{
    ScmFile *f;
    if (!r || r->fidx < 0 || r->fidx >= UC_SCM_FILES) return 0;
    f = &g_f[r->fidx];
    return (f->used && f->birth == r->fbirth) ? f : 0;
}

static void job_end(void)
{
    if (g_p) { uc_proc_free(g_p); g_p = 0; }
    free(g_cur.in);
    memset(&g_cur, 0, sizeof g_cur);
    g_outlen = 0;
    g_inat = 0;
    g_in_done = 0;
}

/* `git cat-file --batch` answers a request and waits for the next one, so it
 * never exits and there is nothing to wait for.  Its reply is framed - a
 * header line and then exactly that many bytes - so completeness is a fact
 * rather than a guess.  1 when the whole reply has arrived. */
static int job_ready(void)
{
    int i, hdr = -1, size = 0, digits = 0;
    const char *sp = 0;
    if (g_cur.kind != J_BASE) return 0;
    for (i = 0; i < g_outlen; i++) if (g_out[i] == '\n') { hdr = i; break; }
    if (hdr < 0) return 0;
    for (i = hdr - 1; i >= 0; i--) if (g_out[i] == ' ') { sp = g_out + i + 1; break; }
    if (!sp) return 1;                      /* "<name> missing" - a whole answer */
    for (i = 0; sp + i < g_out + hdr; i++) {
        if (sp[i] < '0' || sp[i] > '9') { digits = -1; break; }
        size = size * 10 + (sp[i] - '0');
        digits++;
    }
    if (digits <= 0) return 1;              /* not a size: also a whole answer */
    return g_outlen >= hdr + 1 + size;
}

/* ---- what each kind of reply means ---------------------------------------- */

/* No blob came back, for any of the reasons there are: no git on the PATH, not
 * a repository, a repository with no commit yet, or a path git does not have.
 * The file keeps its marks - drawn against the local snapshot, which is what
 * the gutter did before UCD-29 and is still worth having. */
static void base_untracked(ScmFile *f)
{
    if (!f) return;
    f->state = F_READY;
    f->tracked = 0;
    f->diff_valid = 0;
}

static void done_base(ScmFile *f)
{
    int i, hdr = -1, size = 0, digits = 0;
    const char *sp = 0;
    if (!f) return;
    for (i = 0; i < g_outlen; i++) if (g_out[i] == '\n') { hdr = i; break; }
    if (hdr < 0) { base_untracked(f); return; }
    for (i = hdr - 1; i >= 0; i--) if (g_out[i] == ' ') { sp = g_out + i + 1; break; }
    if (!sp) { base_untracked(f); return; }
    for (i = 0; sp + i < g_out + hdr; i++) {
        if (sp[i] < '0' || sp[i] > '9') { digits = -1; break; }
        size = size * 10 + (sp[i] - '0');
        digits++;
    }
    if (digits <= 0 || g_outlen < hdr + 1 + size) { base_untracked(f); return; }

    free(f->base);
    f->base = (char *)malloc((unsigned long)size + 1);
    if (f->base) {
        memcpy(f->base, g_out + hdr + 1, (unsigned long)size);
        f->base[size] = 0;
        f->baselen = size;
        f->tracked = 1;
    } else {
        f->baselen = 0;
        f->tracked = 0;
    }
    f->state = F_READY;
    f->diff_valid = 0;
    uc_repaint();
}

/* `git ls-files -s --full-name .` prints "<mode> <sha> <stage>\t<path>" per
 * entry, with the path relative to the REPOSITORY ROOT.
 *
 * Both halves are taken from git rather than worked out here, and the path is
 * the reason. `git update-index --index-info` resolves its path against the
 * repository root, not the working directory - and when handed one that does
 * not resolve it exits 0, says nothing, and ADDS A PHANTOM ENTRY under the
 * wrong name. A staging operation that reports success, changes nothing and
 * quietly invents a file is the worst available failure, so the path is never
 * assembled from a prefix and a name here; it is copied from the line git
 * printed for this exact file.
 *
 * The mode comes along for the same reason in miniature: assuming 100644
 * would silently drop the executable bit of every script that is staged. */
static void done_ls(ScmFile *f)
{
    int i = 0;
    if (!f) return;
    while (i < g_outlen) {
        int ls = i, tab = -1, eol, j;
        const char *path;
        int plen, nlen;
        for (eol = i; eol < g_outlen && g_out[eol] != '\n'; eol++)
            if (g_out[eol] == '\t' && tab < 0) tab = eol;
        if (tab < 0) { i = eol + 1; continue; }
        path = g_out + tab + 1;
        plen = eol - (tab + 1);
        /* the entry whose LAST path component is this file's name */
        nlen = (int)strlen(f->name);
        if (plen >= nlen && !memcmp(path + plen - nlen, f->name, (unsigned long)nlen) &&
            (plen == nlen || path[plen - nlen - 1] == '/')) {
            for (j = ls; j < eol && g_out[j] != ' '; j++) { }
            if (j - ls > 0 && j - ls < (int)sizeof f->gmode) {
                memcpy(f->gmode, g_out + ls, (unsigned long)(j - ls));
                f->gmode[j - ls] = 0;
            }
            if (plen > 0 && plen < (int)sizeof f->gpath) {
                memcpy(f->gpath, path, (unsigned long)plen);
                f->gpath[plen] = 0;
            }
            return;
        }
        i = eol + 1;
    }
}

static void done_hash(ScmFile *f)
{
    int i = 0;
    if (!f) return;
    while (i < g_outlen && g_out[i] != '\n' && i < (int)sizeof f->pendsha - 1) i++;
    if (i <= 0) { f->pendsha[0] = 0; return; }
    memcpy(f->pendsha, g_out, (unsigned long)i);
    f->pendsha[i] = 0;
}

/* ---- the repository, as a whole (UCD-31) -----------------------------------
 *
 * One root, learned once and reused: every repository-wide command runs from
 * it, because that is the only working directory where `git status`'s paths
 * and `git update-index --stdin`'s paths mean the same thing.
 */
static char        g_root[UC_FULL_MAX];
/* 0 not asked, 2 asking, 1 known, -1 not a repository.  Asked ONCE AT STARTUP
 * rather than when the panel is first shown: the branch belongs in the status
 * bar whether or not anyone has opened Source Control, and every command that
 * acts on the repository - commit, push, pull - needs the root before it can
 * run. Discovering it lazily made all four of those quietly do nothing until
 * the panel had been visited once. */
static int         g_root_state;
static char        g_branch[80];
static UcScmEntry  g_e[UC_SCM_ENTRIES];
static int         g_ne;
static char        g_msg[200];                /* the last thing git said     */
static char        g_want[UC_FULL_MAX];       /* the path being unstaged     */
static char       *g_commit_msg;
static int         g_commit_len;

/* Every open file's baseline is now stale, because the index moved.  Not
 * uc_scm_invalidate(0): that empties the queue, and this is called from inside
 * a job's completion, with the rest of a chain still to run. */
static void baselines_stale(void)
{
    int i;
    for (i = 0; i < UC_SCM_FILES; i++)
        if (g_f[i].used) { g_f[i].state = F_NEW; g_f[i].diff_valid = 0; }
    uc_repaint();
}

static void say(const char *what, int rc)
{
    int n;
    uc_scpy(g_msg, what, (int)sizeof g_msg);
    if (rc == 0) return;
    n = (int)strlen(g_msg);
    /* git's own words, when it had any - the first line of them, since the
     * rest is usually the same advice three ways. */
    if (g_outlen > 0) {
        int i;
        uc_scpy(g_msg + n, ": ", (int)sizeof g_msg - n);
        n = (int)strlen(g_msg);
        for (i = 0; i < g_outlen && g_out[i] != '\n' && n < (int)sizeof g_msg - 1; i++)
            g_msg[n++] = g_out[i];
        g_msg[n] = 0;
    }
}

static void done_toplevel(int rc)
{
    int n = 0;
    while (n < g_outlen && g_out[n] != '\n' && n < (int)sizeof g_root - 1) n++;
    if (rc != 0 || n <= 0) { g_root_state = -1; g_root[0] = 0; return; }
    memcpy(g_root, g_out, (unsigned long)n);
    g_root[n] = 0;
    g_root_state = 1;
}

static void done_branch(void)
{
    int n = 0;
    while (n < g_outlen && g_out[n] != '\n' && n < (int)sizeof g_branch - 1) n++;
    memcpy(g_branch, g_out, (unsigned long)n);
    g_branch[n] = 0;
    /* A detached HEAD has no branch name and --show-current prints nothing. */
    if (!g_branch[0]) uc_scpy(g_branch, "(detached)", (int)sizeof g_branch);
}

/* "XY<space>path\0", per entry.  A rename carries two paths and so ends with
 * an extra "\0<origin>" record, which is skipped rather than shown: the panel
 * has one row per file and the origin is not one. */
static void done_status(void)
{
    int i = 0;
    g_ne = 0;
    while (i < g_outlen && g_ne < UC_SCM_ENTRIES) {
        int s = i, n;
        char x, y;
        while (i < g_outlen && g_out[i]) i++;
        n = i - s;
        i++;                                  /* past the NUL */
        if (n < 4) continue;
        x = g_out[s];
        y = g_out[s + 1];
        uc_scpy(g_e[g_ne].path, g_out + s + 3, (int)sizeof g_e[0].path);
        g_e[g_ne].x = x;
        g_e[g_ne].y = y;
        g_ne++;
        if (x == 'R' || x == 'C') {           /* the origin record follows */
            while (i < g_outlen && g_out[i]) i++;
            i++;
        }
    }
    uc_repaint();
}

/* Unstaging is "put the entry back the way HEAD has it", which needs HEAD's
 * mode and blob for that one path.  There is no way to ask for one path
 * without putting it on a command line, so the whole tree is listed and the
 * line wanted is picked out of it. */
static void done_lstree(ScmFile *unused_f)
{
    int i = 0, want = (int)strlen(g_want);
    char line[UC_FULL_MAX + 64];
    (void)unused_f;
    while (i < g_outlen) {
        int s = i, tab = -1, n, j, k;
        while (i < g_outlen && g_out[i]) { if (g_out[i] == '\t' && tab < 0) tab = i; i++; }
        n = i - s;
        i++;
        if (tab < 0) continue;
        if (i - 1 - (tab + 1) != want ||
            memcmp(g_out + tab + 1, g_want, (unsigned long)want)) continue;
        /* "<mode> <type> <sha>\t<path>" -> "<mode> <sha>\t<path>" */
        for (j = s; j < tab && g_out[j] != ' '; j++) { }
        for (k = j + 1; k < tab && g_out[k] != ' '; k++) { }
        {
            int at = 0;
            memcpy(line, g_out + s, (unsigned long)(j - s)); at = j - s;
            line[at++] = ' ';
            memcpy(line + at, g_out + k + 1, (unsigned long)(tab - k - 1));
            at += tab - k - 1;
            line[at++] = '\t';
            memcpy(line + at, g_want, (unsigned long)want); at += want;
            line[at++] = 0;
            job_queue(J_UPDIDX, 0, g_root, line, at);
        }
        g_want[0] = 0;
        return;
        (void)n;
    }
    /* Not in HEAD at all: it was newly added, so unstaging means removing the
     * entry rather than restoring one. */
    if (g_want[0]) {
        int at = (int)strlen(g_want);
        memcpy(line, g_want, (unsigned long)at);
        line[at++] = 0;
        job_queue(J_RMIDX, 0, g_root, line, at);
        g_want[0] = 0;
    }
}

static void repo_refresh(void)
{
    if (g_root_state != 1) return;
    job_queue(J_BRANCH, 0, g_root, 0, 0);
    job_queue(J_STATUS, 0, g_root, 0, 0);
}

static void job_finish(int rc)
{
    ScmFile *f = req_file(&g_cur);
    int kind = g_cur.kind;
    char cwd[UC_FULL_MAX];
    uc_scpy(cwd, g_cur.cwd, (int)sizeof cwd);

    switch (kind) {
    case J_BASE:   done_base(f);  break;
    case J_LS:     if (rc == 0) done_ls(f);   break;
    case J_HASH:   if (rc == 0) done_hash(f); break;
    case J_UPDIDX: break;
    case J_TOPLEVEL: done_toplevel(rc); break;
    case J_BRANCH:   if (rc == 0) done_branch(); break;
    case J_STATUS:   if (rc == 0) done_status(); break;
    case J_LSTREE:   if (rc == 0) done_lstree(0); else g_want[0] = 0; break;
    case J_ADD:      say("Staged", rc); break;
    case J_RMIDX:    say("Unstaged", rc); break;
    case J_COMMIT:   say(rc == 0 ? "Committed" : "Commit failed", rc); break;
    case J_PUSH:     say(rc == 0 ? "Pushed" : "Push failed", rc); break;
    case J_PULL:     say(rc == 0 ? "Pulled" : "Pull failed", rc); break;
    }

    /* Repository-wide follow-ups, before the per-file chain, because those
     * jobs carry no file and would fall out of the `if (!f)` below. */
    switch (kind) {
    case J_TOPLEVEL:
        if (g_root_state == 1) repo_refresh();
        job_end();
        return;
    case J_ADD: case J_RMIDX: case J_COMMIT: case J_PUSH: case J_PULL:
        job_end();
        baselines_stale();
        repo_refresh();
        uc_notify(g_msg, rc == 0 ? UC_SEV_INFO : UC_SEV_ERROR);
        return;
    case J_UPDIDX:
        /* Shared by staging a hunk and by unstaging a file: only the first
         * has a file attached, and the second still has to refresh. */
        if (!f) { job_end(); baselines_stale(); repo_refresh(); return; }
        break;
    case J_LSTREE:
        job_end();
        return;
    default: break;
    }
    job_end();

    /* The staging chain, continued now that the previous step's answer is in.
     * Each step is queued rather than run, so it goes through the same one-at-
     * a-time discipline as everything else. */
    if (!f) return;
    if (kind == J_LS) {
        /* No entry for this file means git does not have it - it is untracked,
         * or the working directory is not in the repository the document came
         * from. Dropping the pending content here matters: it is also the
         * "staging in flight" flag, and leaving it set would refuse every
         * later attempt for this file. */
        if (!f->pend || !f->gpath[0]) file_drop_pend(f);
        else job_queue(J_HASH, f, cwd, f->pend, f->pendlen);
    } else if (kind == J_HASH) {
        if (!f->pendsha[0] || !f->gpath[0]) file_drop_pend(f);
        else {
            char line[UC_FULL_MAX + 64];
            int n;
            uc_scpy(line, f->gmode[0] ? f->gmode : "100644", (int)sizeof line);
            n = (int)strlen(line);
            line[n++] = ' ';
            uc_scpy(line + n, f->pendsha, (int)sizeof line - n);
            n = (int)strlen(line);
            line[n++] = '\t';
            uc_scpy(line + n, f->gpath, (int)sizeof line - n);
            n = (int)strlen(line);
            line[n++] = 0;                /* -z: the record ends with a NUL */
            job_queue(J_UPDIDX, f, cwd, line, n);
        }
    } else if (kind == J_UPDIDX) {
        /* The index has moved, so the baseline has.  Re-asking is also the
         * only honest confirmation available: update-index reports success
         * whether or not it did anything, so what proves the hunk was staged
         * is the baseline coming back different. */
        file_drop_pend(f);
        f->state = F_NEW;
        f->diff_valid = 0;
    }
}

static void job_start(ScmReq *r)
{
    g_cur = *r;
    memset(r, 0, sizeof *r);
    g_p = uc_proc_spawn_pipes(job_cmd(g_cur.kind),
                              g_cur.cwd[0] ? g_cur.cwd : 0);
    if (!g_p) {
        ScmFile *f = req_file(&g_cur);
        if (g_cur.kind == J_BASE) base_untracked(f);
        job_end();
        return;
    }
    g_inat = 0;
    g_in_done = 0;
    g_outlen = 0;
    g_started = uno_dbg_uptime_ms();
}

void uc_scm_tick(void)
{
    ScmFile *f;
    int i;

    if (g_p) {
        /* A child on pipes has a non-blocking stdin and may take less than it
         * is given, so the request is written across frames if it has to be. */
        if (g_inat < g_cur.inlen) {
            int w = uc_proc_write(g_p, g_cur.in + g_inat, g_cur.inlen - g_inat);
            if (w > 0) g_inat += w;
        }
        if (!g_in_done && g_inat >= g_cur.inlen && g_cur.kind != J_BASE) {
            /* Everything except cat-file --batch reads UNTIL END OF INPUT and
             * cannot finish while we hold the pipe open (UCD-30). */
            uc_proc_close_stdin(g_p);
            g_in_done = 1;
        }
        for (;;) {
            int got;
            if (!out_reserve(g_outlen + 8192)) { job_finish(-1); return; }
            got = uc_proc_read(g_p, g_out + g_outlen, 8192);
            if (got > 0) { g_outlen += got; continue; }
            if (got < 0) {                       /* the child ended and drained */
                job_finish(uc_proc_exit_code(g_p));
                return;
            }
            break;                               /* nothing waiting, which is normal */
        }
        if (job_ready()) { job_finish(0); return; }
        if (uno_dbg_uptime_ms() - g_started > UC_SCM_TIMEOUT_MS) job_finish(-1);
        return;
    }
    for (i = 0; i < UC_SCM_QUEUE; i++)
        if (g_q[i].used) { job_start(&g_q[i]); return; }
    /* Where is the repository?  Asked once, at the first frame that has
     * nothing else to do, because the status bar's branch and every
     * repository-wide command depend on the answer. */
    if (g_root_state == 0) {
        char wd[UC_FULL_MAX];
        if (!uc_proc_available() || !uc_proc_workdir(0, "", wd, (int)sizeof wd)) {
            g_root_state = -1;
        } else {
            g_root_state = 2;
            job_queue(J_TOPLEVEL, 0, wd, 0, 0);
            return;
        }
    }
    /* Nothing queued: does any known file still need its baseline? */
    for (i = 0; i < UC_SCM_FILES; i++) {
        f = &g_f[i];
        if (f->used && f->state == F_NEW) {
            char wd[UC_FULL_MAX];
            char req[UC_FULL_MAX + 16];
            int n;
            if (!uc_proc_available() ||
                !uc_proc_workdir(f->vol, f->dir, wd, (int)sizeof wd)) {
                base_untracked(f);
                continue;
            }
            /* ":./NAME" is the INDEX's copy, and the ./ makes git resolve it
             * against the child's working directory - which is the file's own,
             * so no repository root has to be found first.
             *
             * The index rather than HEAD, because the index is what "changed"
             * means to git and what staging moves: a hunk staged from this
             * view has to STOP being shown as changed, and against HEAD it
             * would not. For a file with nothing staged the two are identical,
             * which is the common case. */
            uc_scpy(req, ":./", (int)sizeof req);
            n = (int)strlen(req);
            uc_scpy(req + n, f->name, (int)sizeof req - n);
            n = (int)strlen(req);
            if (n < (int)sizeof req - 1) { req[n++] = '\n'; req[n] = 0; }
            f->state = F_ASKING;
            job_queue(J_BASE, f, wd, req, n);
            return;
        }
    }
}

void uc_scm_shutdown(void)
{
    int i;
    job_end();
    for (i = 0; i < UC_SCM_QUEUE; i++) { free(g_q[i].in); memset(&g_q[i], 0, sizeof g_q[i]); }
    for (i = 0; i < UC_SCM_FILES; i++) if (g_f[i].used) file_drop(&g_f[i]);
    free(g_out); g_out = 0; g_outcap = 0;
    uc_diff_free_scratch();
}

void uc_scm_invalidate(UcDoc *d)
{
    int i;
    if (!d) {
        /* Everything, baselines included: a commit, a checkout or a stash
         * happened outside the editor and the index is not what it was. */
        job_end();
        for (i = 0; i < UC_SCM_QUEUE; i++) { free(g_q[i].in); memset(&g_q[i], 0, sizeof g_q[i]); }
        for (i = 0; i < UC_SCM_FILES; i++) if (g_f[i].used) file_drop(&g_f[i]);
        uc_repaint();
        return;
    }
    /* One document, its diff only.  Saving a file does not move the index, so
     * a tracked baseline is still good; what a save replaces is the local
     * snapshot an UNtracked file is compared against. */
    {
        ScmFile *f = file_find(d, 0);
        if (f) file_drop_diff(f);
    }
    /* A save changes what `git status` would say about this file, and the
     * panel has nothing else to hear it from. */
    if (g_root_state == 1) repo_refresh();
}

/* ---- what the gutter and the diff view ask --------------------------------- */

static ScmFile *file_ready(UcDoc *d)
{
    ScmFile *f;
    const char *base;
    int baselen, nl;

    if (!d || !d->text) return 0;
    f = file_find(d, 1);
    if (!f) return 0;
    if (f->state != F_READY) return 0;          /* the answer is still coming */

    base    = f->tracked ? f->base    : d->base;
    baselen = f->tracked ? f->baselen : d->baselen;
    if (!base) return 0;

    nl = uc_line_count(d);
    if (f->diff_valid && f->diff_rev == d->rev && f->diff_base == base &&
        f->diff_baselen == baselen && f->nflag == nl)
        return f;

    file_drop_diff(f);
    if (nl <= 0) return 0;
    /* Not zeroed here: uc_diff_lines clears the capacity it is given before it
     * writes anything, and on failure the array is freed unread. */
    f->flag = (unsigned char *)malloc((unsigned long)nl);
    if (!f->flag) return 0;
    f->nflag = nl;
    /* The counts are not kept: nothing reads them yet, and whoever needs them
     * can ask uc_diff_lines for them. */
    if (!uc_diff_lines(base, baselen, d->text, d->len, f->flag, nl, 0, 0)) {
        file_drop_diff(f);
        return 0;
    }
    f->diff_valid    = 1;
    f->diff_rev      = d->rev;
    f->diff_base     = base;
    f->diff_baselen  = baselen;
    return f;
}

const unsigned char *uc_scm_flags(UcDoc *d, int *n)
{
    ScmFile *f = file_ready(d);
    if (n) *n = f ? f->nflag : 0;
    return f ? f->flag : 0;
}

int uc_scm_tracked(UcDoc *d)
{
    ScmFile *f = file_find(d, 0);
    return f && f->state == F_READY && f->tracked;
}

const char *uc_scm_base(UcDoc *d, int *len)
{
    ScmFile *f = file_ready(d);
    if (len) *len = 0;
    if (!f) return 0;
    if (f->tracked) { if (len) *len = f->baselen; return f->base; }
    if (len) *len = d->baselen;
    return d->base;
}

int uc_scm_busy(void) { return g_p != 0; }

/* ---- the repository, as the panel sees it (UCD-31) -------------------------- */

/* Ask for the root once, then the branch and the status.  Called by the panel
 * whenever it is shown, which is what keeps it current without a file watcher
 * (UCD-41) - and by every command that changes the repository. */
void uc_scm_status_refresh(void)
{
    /* The root is found at startup by uc_scm_tick(); until it answers there is
     * nothing to refresh, and the tick will run repo_refresh() itself when it
     * lands. */
    repo_refresh();
}

int uc_scm_repo(void) { return g_root_state == 1; }
const char *uc_scm_branch_name(void) { return g_root_state == 1 ? g_branch : ""; }
const char *uc_scm_message(void) { return g_msg; }
int uc_scm_changes(void) { return g_ne; }

const UcScmEntry *uc_scm_change(int i)
{
    return (i >= 0 && i < g_ne) ? &g_e[i] : 0;
}

/* `git status` reports a path relative to the repository root, and every job
 * below runs FROM that root - which is the only working directory where
 * update-index's stdin paths mean the same thing (see job_cmd). */
void uc_scm_stage_file(int i)
{
    char line[UC_FULL_MAX + 4];
    int n;
    if (g_root_state != 1 || i < 0 || i >= g_ne) return;
    n = (int)strlen(g_e[i].path);
    if (n <= 0 || n >= (int)sizeof line - 1) return;
    memcpy(line, g_e[i].path, (unsigned long)n);
    line[n++] = 0;
    job_queue(J_ADD, 0, g_root, line, n);
}

void uc_scm_unstage_file(int i)
{
    if (g_root_state != 1 || i < 0 || i >= g_ne) return;
    uc_scpy(g_want, g_e[i].path, (int)sizeof g_want);
    job_queue(J_LSTREE, 0, g_root, 0, 0);
}

void uc_scm_commit(const char *msg)
{
    int n;
    if (g_root_state != 1 || !msg || !msg[0]) return;
    n = (int)strlen(msg);
    free(g_commit_msg);
    g_commit_msg = (char *)malloc((unsigned long)n + 1);
    if (!g_commit_msg) return;
    memcpy(g_commit_msg, msg, (unsigned long)n + 1);
    g_commit_len = n;
    job_queue(J_COMMIT, 0, g_root, g_commit_msg, g_commit_len);
}

void uc_scm_push(void) { if (g_root_state == 1) job_queue(J_PUSH, 0, g_root, 0, 0); }
void uc_scm_pull(void) { if (g_root_state == 1) job_queue(J_PULL, 0, g_root, 0, 0); }

/* ---- staging ---------------------------------------------------------------
 *
 * "Stage this hunk" means "the index should now hold exactly this content",
 * and saying that directly is what this does: build the content, write it as a
 * blob, point the index entry at the blob.
 *
 * The alternative is to generate a unified diff and `git apply --cached` it,
 * which is one command instead of three and is worse in every other way. It
 * has to get context lines, 1-based line arithmetic and "\ No newline at end
 * of file" all correct; it can half-apply; and when the path is not what git
 * expected it SKIPS THE PATCH, prints nothing, and exits 0. Two of those three
 * failures are silent, and a silent failure to stage is one the user only
 * finds out about after committing.
 */
/* Byte offset where `line` starts, counted the way uc_diff_nlines counts. */
static int line_off(const char *s, int len, int line)
{
    int i, n = 0;
    if (line <= 0) return 0;
    for (i = 0; i < len; i++)
        if (s[i] == '\n' && ++n == line) return i + 1;
    return len;
}

int uc_scm_stage_hunk(UcDoc *d, const UcDiffHunk *h)
{
    ScmFile *f;
    const char *base;
    int baselen, na, cut0, cut1, ms, me, cap, at = 0;
    char wd[UC_FULL_MAX];
    char *out;

    if (!d || !h) return 0;
    if (!uc_proc_available()) return 0;
    f = file_ready(d);
    if (!f || !f->tracked || !f->base) return 0;
    if (f->pend) return 0;                     /* one at a time, per file */
    if (!uc_proc_workdir(f->vol, f->dir, wd, (int)sizeof wd)) return 0;

    base = f->base; baselen = f->baselen;
    na = uc_diff_nlines(base, baselen);
    if (h->a0 < 0 || h->an < 0 || h->a0 + h->an > na) return 0;
    if (h->b0 < 0 || h->bn < 0 || h->b0 + h->bn > uc_line_count(d)) return 0;

    /* Three spans, not a loop over lines: the index's copy up to the hunk, the
     * buffer's replacement for it, and the index's copy after it.  Splicing
     * whole byte ranges keeps every line's own line ending exactly as it was
     * on the side it came from, including a last line that has none. */
    cut0 = line_off(base, baselen, h->a0);
    cut1 = line_off(base, baselen, h->a0 + h->an);
    ms   = uc_line_start(d, h->b0);
    me   = uc_line_start(d, h->b0 + h->bn);
    if (h->bn == 0) me = ms;

    cap = cut0 + (me - ms) + (baselen - cut1) + 2;
    out = (char *)malloc((unsigned long)cap);
    if (!out) return 0;
    memcpy(out, base, (unsigned long)cut0); at = cut0;
    memcpy(out + at, d->text + ms, (unsigned long)(me - ms)); at += me - ms;
    /* The buffer's last line has no newline after it. If anything follows, one
     * has to be put back or two lines are joined into one. */
    if (at > 0 && out[at - 1] != '\n' && cut1 < baselen) out[at++] = '\n';
    memcpy(out + at, base + cut1, (unsigned long)(baselen - cut1));
    at += baselen - cut1;

    f->pend = out;
    f->pendlen = at;
    f->pendsha[0] = 0;
    /* Ask git where this file is first: the path update-index needs is the
     * repository's, and getting it wrong invents a file rather than failing. */
    job_queue(J_LS, f, wd, 0, 0);
    return 1;
}
