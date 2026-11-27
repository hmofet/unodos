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
 * uc_dv.c - the diff view: this file against the index, side by side or
 * inline, with per-hunk stage and revert (UCD-30).
 *
 * IT IS A MODE ON AN EDITOR, NOT A SECOND DOCUMENT.  VS Code models a diff as
 * an editor input holding two resources; here a tab IS a document, and the
 * only diff this editor can show is the one the gutter is already marking -
 * this file, against the baseline uc_scm.c has already fetched and cached.
 * So the diff is a flag on the document and the painter forks on it.  The
 * deviation that buys: one file cannot be shown diffed in one group and plain
 * in the other, because there is one flag and not one per group.
 *
 * THE ROWS ARE THE DATA STRUCTURE.  Everything hard about drawing a diff is
 * alignment - which baseline line faces which current line, and where a side
 * has nothing to show.  That is settled once, into a list of rows, and both
 * layouts and the whole hit test then read it.  Side by side pairs a deletion
 * with the insertion it sits against so an edited line faces its old self;
 * inline lists the removals and then the additions, the way a patch reads.
 *
 * NO SYNTAX COLOURING IN HERE YET.  The current side is a UcDoc and could be
 * tokenized, but the baseline is a plain buffer with no document behind it,
 * and colouring one side only looks like a rendering fault rather than a
 * choice.  Both sides are drawn in the editor's foreground with the add and
 * remove tints behind them, which is what `git diff` shows and is legible.
 * ======================================================================== */
#include "unocode.h"
#include "uc_scm.h"

enum { DV_SAME = 0, DV_DEL, DV_ADD, DV_MOD };

typedef struct {
    int   a, b;            /* baseline line, current line; -1 = this side is empty */
    short hunk;            /* which hunk, or -1 for unchanged context */
    unsigned char kind;
} DvRow;

#define DV_HUNKS 512

static UcDoc      *g_doc;
static unsigned    g_rev;
static const char *g_base;
static int         g_baselen, g_side_built;
static DvRow      *g_row;
static int         g_nrow, g_rowcap;
static UcDiffHunk  g_h[DV_HUNKS];
static int         g_nh;

/* Byte range of one line of a plain buffer, counted the way uc_diff_nlines
 * counts.  Walking from the top for every row would be quadratic, so the last
 * answer is remembered and a forward walk resumes from it - the painter asks
 * in order, which is exactly the case that makes this work. */
static int base_line(const char *s, int len, int line, int *end)
{
    static const char *c_s;
    static int c_line, c_off;
    int i, start = 0, at = 0;
    if (s == c_s && line >= c_line) { at = c_line; start = c_off; }
    for (i = start; i < len && at < line; i++) if (s[i] == '\n') { start = i + 1; at++; }
    if (at < line) { if (end) *end = len; return len; }
    c_s = s; c_line = at; c_off = start;
    for (i = start; i < len && s[i] != '\n'; i++) { }
    if (end) *end = i;
    return start;
}

static int row_push(int a, int b, int kind, int hunk)
{
    if (g_nrow >= g_rowcap) {
        int cap = g_rowcap ? g_rowcap * 2 : 512;
        DvRow *p = (DvRow *)realloc(g_row, (unsigned long)cap * sizeof(DvRow));
        if (!p) return 0;
        g_row = p; g_rowcap = cap;
    }
    g_row[g_nrow].a = a;
    g_row[g_nrow].b = b;
    g_row[g_nrow].kind = (unsigned char)kind;
    g_row[g_nrow].hunk = (short)hunk;
    g_nrow++;
    return 1;
}

static int dv_side_by_side(void)
{
    return uc_cfg_bool("diffEditor.renderSideBySide");
}

/* Rebuild the row list if anything it was built from has moved. */
static int dv_build(UcDoc *d)
{
    const char *base;
    int baselen = 0, i = 0, j = 0, k, side = dv_side_by_side();

    base = uc_scm_base(d, &baselen);
    if (!base) { g_doc = 0; g_nrow = 0; g_nh = 0; return 0; }
    if (d == g_doc && d->rev == g_rev && base == g_base &&
        baselen == g_baselen && side == g_side_built)
        return 1;

    g_doc = d; g_rev = d->rev; g_base = base; g_baselen = baselen;
    g_side_built = side;
    g_nrow = 0;
    g_nh = uc_diff_hunks(base, baselen, d->text, d->len, g_h, DV_HUNKS);
    if (g_nh < 0) { g_nh = 0; g_doc = 0; return 0; }
    if (g_nh > DV_HUNKS) g_nh = DV_HUNKS;   /* more than will fit: show what does */

    for (k = 0; k < g_nh; k++) {
        UcDiffHunk *h = &g_h[k];
        while (i < h->a0) { if (!row_push(i, j, DV_SAME, -1)) return 0; i++; j++; }
        if (side) {
            /* An edited line faces its old self: pair the removals with the
             * insertions they sit against, and only the surplus stands alone. */
            int pair = h->an < h->bn ? h->an : h->bn, p;
            for (p = 0; p < pair; p++)         row_push(h->a0 + p, h->b0 + p, DV_MOD, k);
            for (p = pair; p < h->an; p++)     row_push(h->a0 + p, -1, DV_DEL, k);
            for (p = pair; p < h->bn; p++)     row_push(-1, h->b0 + p, DV_ADD, k);
        } else {
            /* Inline reads as a patch does: what went, then what came. */
            int p;
            for (p = 0; p < h->an; p++) row_push(h->a0 + p, -1, DV_DEL, k);
            for (p = 0; p < h->bn; p++) row_push(-1, h->b0 + p, DV_ADD, k);
        }
        i = h->a0 + h->an;
        j = h->b0 + h->bn;
    }
    { int na = uc_diff_nlines(base, baselen), nb = uc_line_count(d);
      while (i < na && j < nb) { row_push(i, j, DV_SAME, -1); i++; j++; } }
    return 1;
}

int uc_dv_rows(UcDoc *d)
{
    if (!d || !d->diff_view) return 0;
    if (!dv_build(d)) return 0;
    return g_nrow;
}

int uc_dv_hunks(UcDoc *d)
{
    if (!d || !d->diff_view) return 0;
    if (!dv_build(d)) return 0;
    return g_nh;
}

/* ---- painting -------------------------------------------------------------- */

static int dv_lh(void)  { return uc_line_h(); }
static int dv_cw(void)  { return uc_char_w(); }

/* The visible rows of the view's own rect, minus the header. */
static int dv_visible(UcRect r) { return (r.h - uc_ui_h() - 4) / dv_lh(); }

static void draw_side(UcRect col, UcDoc *d, int first, int nvis,
                      int use_a, int numw)
{
    fb_px fg  = uc_col(UC_C_EDITOR_FG);
    fb_px bg  = uc_col(UC_C_EDITOR_BG);
    fb_px dim = uc_blend(fg, bg, 110);
    fb_px addbg = uc_blend(uc_col(UC_C_GUTTER_ADDED), bg, 62);
    fb_px delbg = uc_blend(uc_col(UC_C_GUTTER_DELETED), bg, 62);
    /* No filler colour of its own: a row a side has nothing for is left as
     * background, which reads as absence rather than as a fourth kind. */
    int i, cw = dv_cw(), lh = dv_lh();

    for (i = 0; i < nvis && first + i < g_nrow; i++) {
        DvRow *w = &g_row[first + i];
        int y = col.y + i * lh;
        int line = use_a ? w->a : w->b;
        int tinted = (use_a && (w->kind == DV_DEL || w->kind == DV_MOD)) ||
                     (!use_a && (w->kind == DV_ADD || w->kind == DV_MOD));
        char num[16];
        int s, e;

        if (tinted) fb_fill_rect(col.x, y, col.w, lh, use_a ? delbg : addbg);
        if (line < 0) continue;

        uc_itoa(num, line + 1);
        uc_mono(col.x + 4 + (numw - (int)strlen(num)) * cw, y, num, dim, 0);
        if (use_a) {
            s = base_line(g_base, g_baselen, line, &e);
            uc_mono_n(col.x + 8 + numw * cw, y, g_base + s, e - s, fg, 0);
        } else {
            s = uc_line_start(d, line);
            e = uc_line_end(d, line);
            uc_mono_n(col.x + 8 + numw * cw, y, d->text + s, e - s, fg, 0);
        }
    }
}

static void draw_inline(UcRect r, UcDoc *d, int first, int nvis, int numw)
{
    fb_px fg  = uc_col(UC_C_EDITOR_FG);
    fb_px bg  = uc_col(UC_C_EDITOR_BG);
    fb_px dim = uc_blend(fg, bg, 110);
    fb_px addbg = uc_blend(uc_col(UC_C_GUTTER_ADDED), bg, 62);
    fb_px delbg = uc_blend(uc_col(UC_C_GUTTER_DELETED), bg, 62);
    int i, cw = dv_cw(), lh = dv_lh();

    for (i = 0; i < nvis && first + i < g_nrow; i++) {
        DvRow *w = &g_row[first + i];
        int y = r.y + i * lh;
        char num[16];
        const char *sign = w->kind == DV_DEL ? "-" : w->kind == DV_ADD ? "+" : " ";
        int s, e;

        if (w->kind == DV_DEL) fb_fill_rect(r.x, y, r.w, lh, delbg);
        if (w->kind == DV_ADD) fb_fill_rect(r.x, y, r.w, lh, addbg);

        uc_itoa(num, (w->kind == DV_DEL ? w->a : w->b) + 1);
        uc_mono(r.x + 4 + (numw - (int)strlen(num)) * cw, y, num, dim, 0);
        uc_mono(r.x + 8 + numw * cw, y, sign, dim, 0);
        if (w->kind == DV_DEL) {
            s = base_line(g_base, g_baselen, w->a, &e);
            uc_mono_n(r.x + 8 + (numw + 2) * cw, y, g_base + s, e - s, fg, 0);
        } else {
            int ln = w->b >= 0 ? w->b : 0;
            s = uc_line_start(d, ln);
            e = uc_line_end(d, ln);
            uc_mono_n(r.x + 8 + (numw + 2) * cw, y, d->text + s, e - s, fg, 0);
        }
    }
}

/* The two actions, drawn on the selected hunk's first visible row.  They are
 * on the SELECTED hunk only: a label on every hunk turns a diff into a wall of
 * buttons, and there is nowhere to put them that does not cover the text. */
static UcRect g_stage_hit, g_revert_hit;

static void draw_actions(UcRect r, UcDoc *d, int first, int nvis)
{
    int i, lh = dv_lh();
    g_stage_hit.w = g_revert_hit.w = 0;
    if (d->dv_sel < 0 || d->dv_sel >= g_nh) return;
    for (i = 0; i < nvis && first + i < g_nrow; i++) {
        DvRow *w = &g_row[first + i];
        int y, wS, wR, x;
        const char *sl = uc_scm_busy() ? "working" : "Stage";
        if (w->hunk != d->dv_sel) continue;
        if (first + i > 0 && g_row[first + i - 1].hunk == d->dv_sel) continue;
        y = r.y + i * lh;
        wS = uc_ui_text_w(sl) + 12;
        wR = uc_ui_text_w("Revert") + 12;
        x = r.x + r.w - wS - wR - 12;
        fb_fill_rect(x, y, wS, lh, uc_col(UC_C_BUTTON_BG));
        uc_ui_text(x + 6, y, sl, uc_col(UC_C_BUTTON_FG));
        g_stage_hit = (UcRect){ x, y, wS, lh };
        x += wS + 6;
        fb_fill_rect(x, y, wR, lh, uc_col(UC_C_BUTTON_BG));
        uc_ui_text(x + 6, y, "Revert", uc_col(UC_C_BUTTON_FG));
        g_revert_hit = (UcRect){ x, y, wR, lh };
        return;
    }
}

void uc_dv_draw(UcRect r, UcDoc *d, int focused)
{
    fb_px bg = uc_col(UC_C_EDITOR_BG);
    int nvis, numw = 4, uih = uc_ui_h();
    char head[160];
    UcRect body;

    fb_fill_rect(r.x, r.y, r.w, r.h, bg);
    if (!d) return;
    if (!dv_build(d)) {
        uc_ui_text(r.x + 12, r.y + 8,
                   uc_scm_tracked(d) ? "Working out what changed..."
                                     : "This file is not in the index - nothing to compare",
                   uc_blend(uc_col(UC_C_EDITOR_FG), bg, 110));
        return;
    }

    /* header */
    fb_fill_rect(r.x, r.y, r.w, uih + 4, uc_col(UC_C_TAB_INACTIVE_BG));
    if (g_nh == 0)
        uc_scpy(head, "No changes against the index", (int)sizeof head);
    else {
        char n[16];
        uc_itoa(n, g_nh);
        uc_scpy(head, n, (int)sizeof head);
        uc_scpy(head + strlen(head),
                g_nh == 1 ? " change against the index"
                          : " changes against the index",
                (int)sizeof head - (int)strlen(head));
    }
    uc_ui_text(r.x + 10, r.y + 2, head, uc_col(UC_C_EDITOR_FG));

    body = (UcRect){ r.x, r.y + uih + 4, r.w, r.h - uih - 4 };
    nvis = dv_visible(r);
    if (d->dv_scroll > g_nrow - 1) d->dv_scroll = g_nrow - 1;
    if (d->dv_scroll < 0) d->dv_scroll = 0;

    if (dv_side_by_side()) {
        int half = body.w / 2;
        UcRect L = { body.x, body.y, half - 1, body.h };
        UcRect R = { body.x + half + 1, body.y, body.w - half - 1, body.h };
        draw_side(L, d, d->dv_scroll, nvis, 1, numw);
        draw_side(R, d, d->dv_scroll, nvis, 0, numw);
        fb_vline(body.x + half, body.y, body.h, uc_col(UC_C_PANEL_BORDER));
        draw_actions(R, d, d->dv_scroll, nvis);
    } else {
        draw_inline(body, d, d->dv_scroll, nvis, numw);
        draw_actions(body, d, d->dv_scroll, nvis);
    }
    if (focused) fb_vline(r.x, r.y, r.h, uc_col(UC_C_FOCUS_BORDER));
}

/* ---- acting ---------------------------------------------------------------- */

/* Put the baseline's version of this hunk back into the buffer, as ONE undo
 * step: a revert the user changes their mind about has to come back with a
 * single Ctrl+Z, not with one press per line. */
int uc_dv_revert_hunk(UcDoc *d, int hi)
{
    UcDiffHunk *h;
    int s, e, i, len = 0, at = 0;
    char *ins;

    if (!d || !d->diff_view || !dv_build(d)) return 0;
    if (hi < 0 || hi >= g_nh) return 0;
    h = &g_h[hi];

    for (i = 0; i < h->an; i++) {
        int be, bs = base_line(g_base, g_baselen, h->a0 + i, &be);
        len += be - bs + 1;
    }
    ins = (char *)malloc((unsigned long)len + 1);
    if (!ins) return 0;
    for (i = 0; i < h->an; i++) {
        int be, bs = base_line(g_base, g_baselen, h->a0 + i, &be);
        memcpy(ins + at, g_base + bs, (unsigned long)(be - bs));
        at += be - bs;
        ins[at++] = '\n';
    }
    ins[at] = 0;

    s = uc_line_start(d, h->b0);
    e = uc_line_start(d, h->b0 + h->bn);
    if (h->bn == 0) e = s;
    /* The buffer's last line has no newline after it, so a replacement that
     * runs to the end must not carry one either. */
    if (at > 0 && e >= d->len && ins[at - 1] == '\n') at--;

    uc_begin_group(d);
    uc_replace_range(d, s, e, ins, at);
    uc_end_group(d);
    free(ins);
    uc_repaint();
    return 1;
}

int uc_dv_stage_hunk(UcDoc *d, int hi)
{
    if (!d || !d->diff_view || !dv_build(d)) return 0;
    if (hi < 0 || hi >= g_nh) return 0;
    return uc_scm_stage_hunk(d, &g_h[hi]);
}

/* Move the selection, and bring it on screen.  This is how the view is driven
 * from the keyboard; without it every action needs the mouse. */
void uc_dv_go(UcDoc *d, int delta)
{
    int i;
    if (!d || !dv_build(d) || g_nh == 0) return;
    d->dv_sel = (short)(d->dv_sel + delta);
    if (d->dv_sel < 0) d->dv_sel = (short)(g_nh - 1);
    if (d->dv_sel >= g_nh) d->dv_sel = 0;
    for (i = 0; i < g_nrow; i++)
        if (g_row[i].hunk == d->dv_sel) { d->dv_scroll = i > 2 ? i - 2 : 0; break; }
    uc_repaint();
}

int uc_dv_event(UcRect r, UcDoc *d, const unoui_event *e)
{
    int nvis = dv_visible(r), lh = dv_lh(), uih = uc_ui_h();
    if (!d || !d->diff_view || !e) return 0;
    if (!dv_build(d)) return 0;

    if (e->kind == UI_EV_WHEEL) {
        d->dv_scroll += e->wheel * 3;
        if (d->dv_scroll > g_nrow - 1) d->dv_scroll = g_nrow - 1;
        if (d->dv_scroll < 0) d->dv_scroll = 0;
        uc_repaint();
        return 1;
    }
    if (e->kind == UI_EV_MOUSE_DOWN) {
        int row;
        if (g_stage_hit.w && e->x >= g_stage_hit.x &&
            e->x < g_stage_hit.x + g_stage_hit.w &&
            e->y >= g_stage_hit.y && e->y < g_stage_hit.y + g_stage_hit.h) {
            uc_dv_stage_hunk(d, d->dv_sel);
            return 1;
        }
        if (g_revert_hit.w && e->x >= g_revert_hit.x &&
            e->x < g_revert_hit.x + g_revert_hit.w &&
            e->y >= g_revert_hit.y && e->y < g_revert_hit.y + g_revert_hit.h) {
            uc_dv_revert_hunk(d, d->dv_sel);
            return 1;
        }
        row = d->dv_scroll + (e->y - (r.y + uih + 4)) / lh;
        if (row >= 0 && row < g_nrow && g_row[row].hunk >= 0) {
            d->dv_sel = g_row[row].hunk;
            uc_repaint();
        }
        return 1;
    }
    if (e->kind == UI_EV_KEY) {
        switch (e->key) {
        case UI_KEY_DOWN:  d->dv_scroll++; break;
        case UI_KEY_UP:    d->dv_scroll--; break;
        case UI_KEY_PGDN:  d->dv_scroll += nvis; break;
        case UI_KEY_PGUP:  d->dv_scroll -= nvis; break;
        case UI_KEY_HOME:  d->dv_scroll = 0; break;
        case UI_KEY_END:   d->dv_scroll = g_nrow - 1; break;
        default: return 0;
        }
        if (d->dv_scroll > g_nrow - 1) d->dv_scroll = g_nrow - 1;
        if (d->dv_scroll < 0) d->dv_scroll = 0;
        uc_repaint();
        return 1;
    }
    return 0;
}
