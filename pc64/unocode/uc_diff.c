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
 * uc_diff.c - Myers' line diff, in linear space.  See uc_diff.h for why.
 * ======================================================================== */
/* unocode.h, and NOT <string.h> / <stdlib.h>, which is the rule every other
 * file in core/ follows: the core declares the handful of libc entry points it
 * uses itself, as `unsigned long`.  On this build host that is the same type
 * as size_t and either spelling compiles, which is exactly why getting it
 * wrong is invisible here - pc64 is built with mingw, where `unsigned long` is
 * 32 bits and size_t is 64, so its own freestanding string.h and unocode.h
 * declare conflicting prototypes and nothing compiles at all. */
#include "unocode.h"
#include "uc_diff.h"

/* ---- line tables ----------------------------------------------------------
 *
 * A line is compared by HASH first and by bytes second, because the search
 * asks "are these two lines equal" O(ND) times and a memcmp every time is the
 * whole cost of the algorithm.  A hash collision is not a correctness problem
 * - the bytes are still compared - only a compare that was not needed.
 *
 * A trailing '\r' is NOT part of the line.  git hands back a blob RAW: no
 * smudge filter, no end-of-line conversion.  So a repository that stores CRLF
 * gives a baseline with '\r' ending every line, while the editor's buffer
 * holds the file with its line endings already normalised (UcDoc::eol_crlf
 * remembers what to write back).  Comparing those byte for byte marks every
 * line in the file as modified, which is the most confident possible way to
 * be useless.
 */
typedef struct { int off, len; unsigned hash; } DiffLine;

int uc_diff_nlines(const char *s, int len)
{
    int i, n = 1;
    if (!s || len < 0) return 0;
    for (i = 0; i < len; i++) if (s[i] == '\n') n++;
    return n;
}

static void lines_split(const char *s, int len, DiffLine *out, int n)
{
    int i, k = 0, start = 0;
    for (i = 0; i <= len && k < n; i++) {
        if (i == len || s[i] == '\n') {
            int e = i;
            if (e > start && s[e - 1] == '\r') e--;
            out[k].off = start;
            out[k].len = e - start;
            k++;
            start = i + 1;
        }
    }
    while (k < n) { out[k].off = len; out[k].len = 0; k++; }
    for (k = 0; k < n; k++) {
        unsigned h = 2166136261u;
        int j;
        for (j = 0; j < out[k].len; j++) {
            h ^= (unsigned char)s[out[k].off + j];
            h *= 16777619u;
        }
        out[k].hash = h;
    }
}

/* ---- the search ------------------------------------------------------------ */

typedef struct {
    const char *a, *b;
    DiffLine *la, *lb;
    unsigned char *del, *ins;      /* one byte per baseline / current line */
    int *v1, *v2, voff;
} DiffCtx;

static int line_eq(DiffCtx *c, int i, int j)
{
    if (c->la[i].hash != c->lb[j].hash) return 0;
    if (c->la[i].len != c->lb[j].len) return 0;
    return !memcmp(c->a + c->la[i].off, c->b + c->lb[j].off,
                   (unsigned long)c->la[i].len);
}

/* Run the forward and the reverse search one D at a time until they overlap,
 * and report the snake they met on, in coordinates relative to a0/b0.
 *
 * The two searches use the same k = x - y diagonal numbering, but the reverse
 * one counts x BACK from N: its diagonal k corresponds to the forward
 * diagonal delta - k, which is where both overlap tests come from. */
static int mid_snake(DiffCtx *c, int a0, int N, int b0, int M,
                     int *sx, int *sy, int *ex, int *ey)
{
    int delta = N - M, odd = (delta & 1) != 0;
    int maxd = (N + M + 1) / 2 + 1;
    int off = c->voff;
    int *V1 = c->v1, *V2 = c->v2;
    int d, k;

    for (k = -maxd - 1; k <= maxd + 1; k++) { V1[off + k] = -1; V2[off + k] = -1; }
    V1[off + 1] = 0;
    V2[off + 1] = 0;

    for (d = 0; d <= maxd; d++) {
        for (k = -d; k <= d; k += 2) {
            int x, y, x0, y0;
            if (k == -d || (k != d && V1[off + k - 1] < V1[off + k + 1]))
                x = V1[off + k + 1];
            else
                x = V1[off + k - 1] + 1;
            y = x - k;
            x0 = x; y0 = y;
            while (x < N && y < M && line_eq(c, a0 + x, b0 + y)) { x++; y++; }
            V1[off + k] = x;
            /* An odd delta means the two searches can only meet on a FORWARD
             * step, and only on a diagonal the reverse search has already
             * reached at d-1. */
            if (odd) {
                int k2 = delta - k;
                if (k2 >= -(d - 1) && k2 <= d - 1 && V2[off + k2] >= 0 &&
                    x + V2[off + k2] >= N) {
                    *sx = x0; *sy = y0; *ex = x; *ey = y;
                    return 2 * d - 1;
                }
            }
        }
        for (k = -d; k <= d; k += 2) {
            int x, y, x0, y0;
            if (k == -d || (k != d && V2[off + k - 1] < V2[off + k + 1]))
                x = V2[off + k + 1];
            else
                x = V2[off + k - 1] + 1;
            y = x - k;
            x0 = x; y0 = y;
            while (x < N && y < M && line_eq(c, a0 + N - 1 - x, b0 + M - 1 - y))
                { x++; y++; }
            V2[off + k] = x;
            if (!odd) {
                int k1 = delta - k;
                if (k1 >= -d && k1 <= d && V1[off + k1] >= 0 &&
                    V1[off + k1] + x >= N) {
                    /* Turn the snake round: it was found from the far end. */
                    *sx = N - x;  *sy = M - y;
                    *ex = N - x0; *ey = M - y0;
                    return 2 * d;
                }
            }
        }
    }
    return -1;
}

static void diff_rec(DiffCtx *c, int a0, int N, int b0, int M)
{
    int sx = 0, sy = 0, ex = 0, ey = 0, i;

    /* Trim what already matches at both ends.  This is not only the common
     * case made fast - it is what guarantees that anything reaching mid_snake
     * needs at least two edits, so each recursion is strictly smaller and the
     * whole thing terminates. */
    while (N > 0 && M > 0 && line_eq(c, a0, b0)) { a0++; b0++; N--; M--; }
    while (N > 0 && M > 0 && line_eq(c, a0 + N - 1, b0 + M - 1)) { N--; M--; }

    if (N == 0) { for (i = 0; i < M; i++) c->ins[b0 + i] = 1; return; }
    if (M == 0) { for (i = 0; i < N; i++) c->del[a0 + i] = 1; return; }

    if (mid_snake(c, a0, N, b0, M, &sx, &sy, &ex, &ey) < 0 ||
        (sx == 0 && sy == 0 && ex == N && ey == M)) {
        /* Unreachable: after the trims there are at least two edits, and a
         * middle snake of two edits cannot span the whole box.  If it ever
         * does happen, marking the region wholesale is the honest answer and
         * it is the one that terminates. */
        for (i = 0; i < N; i++) c->del[a0 + i] = 1;
        for (i = 0; i < M; i++) c->ins[b0 + i] = 1;
        return;
    }
    diff_rec(c, a0, sx, b0, sy);
    diff_rec(c, a0 + ex, N - ex, b0 + ey, M - ey);
}

/* An edit script says which baseline lines went and which current lines came.
 * A gutter wants to know which lines CHANGED, and those are the same event
 * seen twice - so a run of deletions sitting against a run of insertions is
 * paired off line for line into "modified", and only the surplus on either
 * side is a true addition or a true removal.  Without the pairing, every
 * edited line is drawn as an addition immediately under a deletion marker,
 * which is both louder and less true than what happened.
 *
 * Both runs are consumed on the same visit, so it does not matter whether the
 * script happens to put the insertions before the deletions or after. */
static void script_to_flags(DiffCtx *c, int na, int nb,
                            unsigned char *flags, int nflags,
                            int *n_add, int *n_del)
{
    int i = 0, j = 0, adds = 0, dels = 0;
    while (i < na || j < nb) {
        if ((i < na && c->del[i]) || (j < nb && c->ins[j])) {
            int di = 0, ji = 0, jstart = j, k, pair;
            while (i < na && c->del[i]) { i++; di++; }
            while (j < nb && c->ins[j]) { j++; ji++; }
            pair = di < ji ? di : ji;
            for (k = 0; k < pair; k++)
                if (jstart + k < nflags) flags[jstart + k] |= UC_DIFF_MODIFIED;
            for (k = pair; k < ji; k++)
                if (jstart + k < nflags) flags[jstart + k] |= UC_DIFF_ADDED;
            if (di > ji) {
                /* Lines went and nothing replaced them.  The mark hangs on
                 * the line that now sits where they were - or on the last
                 * line, when they were cut off the end and there is nowhere
                 * below to hang it. */
                int at = j < nb ? j : nb - 1;
                if (at >= 0 && at < nflags) flags[at] |= UC_DIFF_DELETED;
            }
            adds += ji;
            dels += di;
        } else {
            i++; j++;
        }
    }
    if (n_add) *n_add = adds;
    if (n_del) *n_del = dels;
}

/* The V arrays are the only large allocation a diff makes, and a diff runs on
 * every keystroke, so they are grown and kept rather than malloc'd per call. */
static int *g_v1, *g_v2, g_vcap;

void uc_diff_free_scratch(void)
{
    free(g_v1); free(g_v2);
    g_v1 = g_v2 = 0;
    g_vcap = 0;
}

static int v_reserve(int need)
{
    int *p;
    if (need <= g_vcap) return 1;
    p = (int *)realloc(g_v1, (unsigned long)need * sizeof(int));
    if (!p) return 0;
    g_v1 = p;
    p = (int *)realloc(g_v2, (unsigned long)need * sizeof(int));
    if (!p) return 0;
    g_v2 = p;
    g_vcap = need;
    return 1;
}

/* A ceiling, because this is a per-keystroke cost on a file the user chose
 * rather than one we sized.  Past it the honest answer is no marks at all: a
 * gutter that is occasionally blank is survivable, a frame that takes a
 * second is not. */
#define UC_DIFF_MAX_LINES 400000

/* Run the search and leave the edit script in c->del / c->ins.  1 on success,
 * and the caller must call script_free() either way.  Two consumers want the
 * same script - the gutter's per-line flags and the diff view's hunks - and
 * the expensive part is identical for both. */
static int script_build(const char *a, int alen, const char *b, int blen,
                        DiffCtx *c, int *pna, int *pnb)
{
    int na, nb, vneed;

    memset(c, 0, sizeof *c);
    if (!b || blen < 0) return 0;
    if (!a || alen < 0) { a = ""; alen = 0; }

    na = uc_diff_nlines(a, alen);
    nb = uc_diff_nlines(b, blen);
    *pna = na; *pnb = nb;
    if (na + nb > UC_DIFF_MAX_LINES) return 0;

    c->a = a; c->b = b;
    c->la  = (DiffLine *)malloc((unsigned long)na * sizeof(DiffLine));
    c->lb  = (DiffLine *)malloc((unsigned long)nb * sizeof(DiffLine));
    /* malloc + memset rather than calloc: the core declares malloc, realloc
     * and free and no more, so calloc is a libc entry point pc64 has never
     * had to provide and this is not the file to start asking for one in. */
    c->del = (unsigned char *)malloc((unsigned long)na);
    c->ins = (unsigned char *)malloc((unsigned long)nb);
    if (c->del) memset(c->del, 0, (unsigned long)na);
    if (c->ins) memset(c->ins, 0, (unsigned long)nb);
    /* Room for every diagonal the top-level call can reach, indexed from the
     * middle.  Every recursive call is smaller, so this is sized once. */
    vneed = 2 * ((na + nb + 1) / 2 + 3) + 3;
    if (!c->la || !c->lb || !c->del || !c->ins || !v_reserve(vneed)) return 0;
    c->v1 = g_v1; c->v2 = g_v2; c->voff = vneed / 2;

    lines_split(a, alen, c->la, na);
    lines_split(b, blen, c->lb, nb);
    diff_rec(c, 0, na, 0, nb);
    return 1;
}

static void script_free(DiffCtx *c)
{
    free(c->la); free(c->lb); free(c->del); free(c->ins);
    c->la = 0; c->lb = 0; c->del = 0; c->ins = 0;
}

/* The runs of change, in order.  Both sides are consumed on the same visit -
 * a deletion sitting against an insertion is ONE hunk, not a deletion hunk
 * followed by an insertion hunk, because that is the thing a reader means by
 * "this hunk" and the thing `git apply` wants in one @@ header. */
int uc_diff_hunks(const char *a, int alen, const char *b, int blen,
                  UcDiffHunk *out, int cap)
{
    DiffCtx c;
    int na = 0, nb = 0, i = 0, j = 0, n = 0;

    if (!script_build(a, alen, b, blen, &c, &na, &nb)) { script_free(&c); return -1; }
    while (i < na || j < nb) {
        if ((i < na && c.del[i]) || (j < nb && c.ins[j])) {
            UcDiffHunk h;
            h.a0 = i; h.b0 = j;
            while (i < na && c.del[i]) i++;
            while (j < nb && c.ins[j]) j++;
            h.an = i - h.a0;
            h.bn = j - h.b0;
            if (out && n < cap) out[n] = h;
            n++;
        } else {
            i++; j++;
        }
    }
    script_free(&c);
    return n;
}

int uc_diff_lines(const char *a, int alen, const char *b, int blen,
                  unsigned char *flags, int nflags, int *added, int *removed)
{
    DiffCtx c;
    int na = 0, nb = 0;

    if (added)   *added   = 0;
    if (removed) *removed = 0;
    if (!flags || nflags <= 0) return 0;
    memset(flags, 0, (unsigned long)nflags);
    if (!script_build(a, alen, b, blen, &c, &na, &nb)) { script_free(&c); return 0; }
    script_to_flags(&c, na, nb, flags, nflags, added, removed);
    script_free(&c);
    return 1;
}
