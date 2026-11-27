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
 * uc_view.c - the workbench chrome: the activity bar, the side bar and its
 * five views, the editor tab strip, the breadcrumbs, the panel and the status
 * bar, plus the diagnostics and output models they display.
 *
 * These are drawn, not built out of unoui widgets, for the reason given at the
 * top of unocode.h: VS Code's chrome is not a stack of dialog controls, and
 * expressing it as one would have meant either a widget per row of every tree
 * or a set of theme painters no other app would ever use.  What IS shared with
 * the toolkit is the window, the focus model and the event stream.
 *
 * THE EXPLORER IS A FLATTENED TREE.  Expansion state is a list of open
 * directory paths; a refresh walks the workspace and emits one row per visible
 * entry with its depth.  Rebuilding the whole visible list on a change is far
 * cheaper than a node graph with parent pointers to keep consistent, and a FAT
 * volume with 8.3 names cannot hold enough entries for the difference to show.
 * ======================================================================== */
#include "unocode.h"
#include "uc_scm.h"

/* ---- problems --------------------------------------------------------------- */
#define PROB_MAX 128
static UcProblem g_prob[PROB_MAX];
static int       g_nprob;

void uc_problems_clear(const char *source)
{
    int i = 0;
    while (i < g_nprob) {
        if (!source || !strcmp(g_prob[i].source, source)) {
            int k;
            for (k = i; k < g_nprob - 1; k++) g_prob[k] = g_prob[k + 1];
            g_nprob--;
        } else i++;
    }
}

/* SHOWING a problem on a document is a looser question than CLEARING one, and
 * conflating them is a bug that only appears in a tree with two files of the
 * same name.
 *
 * Showing: a build's output names a leaf and nothing more, so its problems
 * carry no directory and have to light up the open document anyway - an empty
 * directory on either side matches.
 *
 * Clearing: a language server republishes one file's diagnostics and expects
 * exactly that file's previous set to go.  With the loose rule, republishing
 * for `main.c` at the workspace root would also wipe `src/main.c`, whose
 * server has no reason to say anything again until it is edited - so the
 * squiggles in one file would vanish when you typed in the other. */
static int same_leaf(const UcProblem *p, int vol, const char *file)
{
    return p->vol == vol && !strcmp(p->file, file);
}

static int same_file(const UcProblem *p, int vol, const char *dir,
                     const char *file)
{
    if (!same_leaf(p, vol, file)) return 0;
    if (!p->dir[0] || !dir || !dir[0]) return 1;
    return !strcmp(p->dir, dir);
}

static int same_file_exact(const UcProblem *p, int vol, const char *dir,
                           const char *file)
{
    if (!same_leaf(p, vol, file)) return 0;
    return !strcmp(p->dir, dir ? dir : "");
}

void uc_problems_clear_file(int vol, const char *dir, const char *file,
                            const char *source)
{
    int i = 0;
    if (!file || !file[0]) return;
    while (i < g_nprob) {
        if ((!source || !strcmp(g_prob[i].source, source)) &&
            same_file_exact(&g_prob[i], vol, dir, file)) {
            int k;
            for (k = i; k < g_nprob - 1; k++) g_prob[k] = g_prob[k + 1];
            g_nprob--;
        } else i++;
    }
}

int uc_problems_add(const UcProblem *p)
{
    if (g_nprob >= PROB_MAX || !p) return 0;
    g_prob[g_nprob++] = *p;
    return 1;
}

int uc_problem_in_doc(UcProblem *p, UcDoc *d)
{
    if (!p || !d) return 0;
    return same_file(p, d->vol, d->dir, d->name);
}

int uc_problems_on_line(UcDoc *d, int line, UcProblem **out, int cap)
{
    int i, n = 0;
    if (!d || !out || cap <= 0) return 0;
    for (i = 0; i < g_nprob && n < cap; i++) {
        /* line is 1-based in a UcProblem and 0-based everywhere in a document */
        if (g_prob[i].line - 1 != line) continue;
        if (!same_file(&g_prob[i], d->vol, d->dir, d->name)) continue;
        out[n++] = &g_prob[i];
    }
    return n;
}

int uc_problems_count(int sev)
{
    int i, n = 0;
    for (i = 0; i < g_nprob; i++) if (sev < 0 || g_prob[i].sev == sev) n++;
    return n;
}

int uc_problems_total(void) { return g_nprob; }
UcProblem *uc_problem_at(int i) { return (i >= 0 && i < g_nprob) ? &g_prob[i] : 0; }

/* ---- output channels --------------------------------------------------------- */
#define OUT_CHANNELS 6
#define OUT_LINES    160
#define OUT_LINEW    100
typedef struct {
    char name[24];
    char line[OUT_LINES][OUT_LINEW];
    int  n, head;
} UcOutChannel;
static UcOutChannel g_out[OUT_CHANNELS];
static int g_nout, g_outsel;

int uc_output_channel(const char *name)
{
    int i;
    for (i = 0; i < g_nout; i++) if (!strcmp(g_out[i].name, name)) return i;
    if (g_nout >= OUT_CHANNELS) return 0;
    i = g_nout++;
    memset(&g_out[i], 0, sizeof g_out[i]);
    uc_scpy(g_out[i].name, name, sizeof g_out[i].name);
    return i;
}

void uc_output_write(int ch, const char *s)
{
    UcOutChannel *c;
    const char *p = s;
    if (ch < 0 || ch >= g_nout || !s) return;
    c = &g_out[ch];
    while (*p) {
        int n = 0;
        char *dst = c->line[(c->head + c->n) % OUT_LINES];
        while (*p && *p != '\n' && n < OUT_LINEW - 1) dst[n++] = *p++;
        dst[n] = 0;
        if (*p == '\n') p++;
        if (c->n < OUT_LINES) c->n++;
        else c->head = (c->head + 1) % OUT_LINES;
    }
}

/* Reading a channel back.  The Output panel painted it from inside this file
 * until UCD-22 needed the same lines outside it - a headless run has no panel
 * to look at, and "the server did talk to us" is only checkable if the traffic
 * log can be printed. */
int uc_output_lines(int ch)
{
    return (ch >= 0 && ch < g_nout) ? g_out[ch].n : 0;
}

const char *uc_output_line(int ch, int i)
{
    if (ch < 0 || ch >= g_nout || i < 0 || i >= g_out[ch].n) return "";
    return g_out[ch].line[(g_out[ch].head + i) % OUT_LINES];
}

void uc_output_show(int ch)
{
    if (ch >= 0 && ch < g_nout) g_outsel = ch;
    uc_show_panel(UC_PANEL_OUTPUT);
}

/* ---- notifications ----------------------------------------------------------- */
#define NOTIF_MAX 4
static struct { char msg[110]; int sev; unsigned long until; } g_notif[NOTIF_MAX];
static int g_nnotif;

void uc_notify(const char *msg, int sev)
{
    int i;
    if (g_nnotif >= NOTIF_MAX) {
        for (i = 0; i < g_nnotif - 1; i++) g_notif[i] = g_notif[i + 1];
        g_nnotif--;
    }
    uc_scpy(g_notif[g_nnotif].msg, msg, sizeof g_notif[0].msg);
    g_notif[g_nnotif].sev = sev;
    g_notif[g_nnotif].until = uno_dbg_uptime_ms() + 5000;
    g_nnotif++;
    uc_repaint();
}

void uc_notif_tick(void)
{
    unsigned long now = uno_dbg_uptime_ms();
    int i = 0;
    while (i < g_nnotif) {
        if (now > g_notif[i].until) {
            int k;
            for (k = i; k < g_nnotif - 1; k++) g_notif[k] = g_notif[k + 1];
            g_nnotif--;
            uc_repaint();
        } else i++;
    }
}

void uc_notif_draw(UcRect wb)
{
    int i, h = uc_ui_h() + 14;
    for (i = 0; i < g_nnotif; i++) {
        /* sized to the message, not the message to the box: UCD-48's toasts
         * NAME the secret store, and a fixed 300px cut the name off - which
         * un-says the one thing the message existed to say */
        int w = uc_ui_text_w(g_notif[i].msg) + 24;
        int y, x;
        if (w < 300) w = 300;
        if (w > wb.w - 40) w = wb.w - 40;
        y = wb.y + wb.h - (i + 1) * (h + 6) - 30;
        x = wb.x + wb.w - w - 16;
        fb_blend_rect(x + 3, y + 3, w, h, uc_col(UC_C_WIDGET_SHADOW), 70);
        fb_fill_rect(x, y, w, h, uc_col(UC_C_NOTIF_BG));
        fb_frame_rect(x, y, w, h, uc_col(UC_C_NOTIF_BORDER));
        fb_fill_rect(x, y, 3, h,
                     g_notif[i].sev == UC_SEV_ERROR ? uc_col(UC_C_ERROR_FG) :
                     g_notif[i].sev == UC_SEV_WARN  ? uc_col(UC_C_WARN_FG)
                                                    : uc_col(UC_C_INFO_FG));
        fb_set_clip(x + 8, y, w - 12, h);
        uc_ui_text(x + 10, y + 7, g_notif[i].msg, uc_col(UC_C_NOTIF_FG));
        fb_reset_clip();
    }
}

/* ---- small drawing helpers ---------------------------------------------------- */
static int row_h(void) { return uc_ui_h() + 7; }

/* A tiny procedural glyph set for the activity bar.  Icon fonts are not
 * available here and a bitmap sheet would be one more asset to ship and keep
 * in step with the themes; these are five shapes drawn from rectangles, and
 * they recolour with the palette for free. */
static void icon_files(int x, int y, int s, fb_px c)
{
    fb_frame_rect(x + s/6, y + s/8, s*2/3, s*3/4, c);
    fb_hline(x + s/4, y + s/3, s/3, c);
    fb_hline(x + s/4, y + s/2, s/2 - 2, c);
    fb_hline(x + s/4, y + s*2/3, s/3, c);
}
static void icon_search(int x, int y, int s, fb_px c)
{
    int r = s / 3;
    fb_frame_rect(x + s/6, y + s/6, r * 2, r * 2, c);
    fb_hline(x + s/6 + r*2 - 2, y + s/6 + r*2 - 2, s/3, c);
    fb_vline(x + s/6 + r*2 + s/3 - 3, y + s/6 + r*2 - 2, s/4, c);
}
static void icon_scm(int x, int y, int s, fb_px c)
{
    fb_frame_rect(x + s/6, y + s/8, 5, 5, c);
    fb_frame_rect(x + s/6, y + s*3/4 - 2, 5, 5, c);
    fb_frame_rect(x + s*2/3, y + s/2 - 2, 5, 5, c);
    fb_vline(x + s/6 + 2, y + s/8 + 5, s/2, c);
    fb_hline(x + s/6 + 2, y + s/2, s/2, c);
}
static void icon_run(int x, int y, int s, fb_px c)
{
    int i;
    for (i = 0; i < s/2; i++)
        fb_vline(x + s/4 + i, y + s/4 + i/2, s/2 - i, c);
    fb_frame_rect(x + s/6, y + s/6, s*2/3, s*2/3, c);
}
static void icon_ext(int x, int y, int s, fb_px c)
{
    int q = s / 3;
    fb_frame_rect(x + s/8, y + s/8, q, q, c);
    fb_frame_rect(x + s/8 + q + 2, y + s/8, q, q, c);
    fb_frame_rect(x + s/8, y + s/8 + q + 2, q, q, c);
    fb_fill_rect(x + s/8 + q + 2, y + s/8 + q + 2, q, q, c);
}
static void icon_chat(int x, int y, int s, fb_px c)
{
    fb_frame_rect(x + s/8, y + s/8, s*3/4, s/2 + 3, c);   /* the bubble      */
    fb_vline(x + s/4, y + s/8 + s/2 + 3, s/5, c);         /* the tail        */
    fb_hline(x + s/4, y + s/8 + s/2 + 2 + s/5, s/8 + 1, c);
    fb_hline(x + s/4, y + s/4 + 2, s/2 - 3, c);           /* two text lines  */
    fb_hline(x + s/4, y + s/4 + 6, s/3, c);
}

static void icon_gear(int x, int y, int s, fb_px c)
{
    fb_frame_rect(x + s/4, y + s/4, s/2, s/2, c);
    fb_hline(x + s/8, y + s/2, s*3/4, c);
    fb_vline(x + s/2, y + s/8, s*3/4, c);
}

/* ---- activity bar --------------------------------------------------------------- */
#define ACT_ICON 34

/* Which icon the keyboard is on while the activity bar has focus (UCD-37a).
 * UC_VIEW_N is the settings gear, which sits after the views and is a target
 * like any other - it just happens to be pinned to the bottom. */
static int g_act_focus;

/* A focus ring, in the theme's focusBorder - EXCEPT where that colour is
 * invisible against what it is being drawn on.
 *
 * Dark+ sets focusBorder to #007FD4 and the status bar to #007ACC. Those are
 * four points apart in blue and identical in red and green, so the ring around
 * a focused status-bar item was rendered perfectly and could not be seen at
 * all - 108 pixels of it, in a colour nobody could distinguish from the strip
 * behind it. A focus indicator that cannot be seen is not a focus indicator,
 * and this is the one task where that is the entire point.
 *
 * So the caller says what the ring sits ON, and a focusBorder too close to it
 * is replaced by whichever of black or white the background is furthest from.
 * The theme still wins wherever it is legible, which is almost everywhere and
 * always in the high-contrast themes. */
static int lum_of(fb_px c)
{
    return ((int)(c & 0xFF) * 77 + (int)((c >> 8) & 0xFF) * 150 +
            (int)((c >> 16) & 0xFF) * 29) >> 8;
}

static void focus_ring(int x, int y, int w, int h, fb_px on)
{
    fb_px c = uc_col(UC_C_FOCUS_BORDER);
    int d = lum_of(c) - lum_of(on);
    if (d < 0) d = -d;
    if (d < 48) c = lum_of(on) < 128 ? FB_RGB(255, 255, 255) : FB_RGB(0, 0, 0);
    fb_hline(x, y, w, c);
    fb_hline(x, y + h - 1, w, c);
    fb_vline(x, y, h, c);
    fb_vline(x + w - 1, y, h, c);
}

void uc_activity_draw(UcRect r)
{
    int i, y = r.y + 4;
    int showfocus = (UC.focus == UC_F_ACTIVITY);
    fb_fill_rect(r.x, r.y, r.w, r.h, uc_col(UC_C_ACTIVITY_BG));
    fb_vline(r.x + r.w - 1, r.y, r.h, uc_col(UC_C_ACTIVITY_BORDER));
    for (i = 0; i < UC_VIEW_N; i++) {
        if (showfocus && i == g_act_focus)
            focus_ring(r.x + 2, y - 1, r.w - 5, ACT_ICON + 2,
                       uc_col(UC_C_ACTIVITY_BG));
        int active = UC.sidebar_visible && UC.view == i;
        fb_px c = active ? uc_col(UC_C_ACTIVITY_FG) : uc_col(UC_C_ACTIVITY_DIM);
        int ix = r.x + (r.w - 22) / 2, iy = y + 6;
        if (active) fb_fill_rect(r.x, y, 2, ACT_ICON, uc_col(UC_C_ACTIVITY_FG));
        switch (i) {
        case UC_VIEW_EXPLORER:   icon_files(ix, iy, 22, c); break;
        case UC_VIEW_SEARCH:     icon_search(ix, iy, 22, c); break;
        case UC_VIEW_SCM:        icon_scm(ix, iy, 22, c); break;
        case UC_VIEW_RUN:        icon_run(ix, iy, 22, c); break;
        case UC_VIEW_EXTENSIONS: icon_ext(ix, iy, 22, c); break;
        case UC_VIEW_ASSIST:     icon_chat(ix, iy, 22, c); break;
        default: break;
        }
        /* the Explorer badge counts unsaved editors, the way VS Code's does */
        if (i == UC_VIEW_EXPLORER) {
            int k, dirty = 0;
            for (k = 0; k < uc_doc_count(); k++) if (uc_doc_at(k)->dirty) dirty++;
            if (dirty) {
                char num[8];
                uc_itoa(num, dirty);
                fb_round_rect(r.x + r.w - 20, y + 18, 15, 14, 7, uc_col(UC_C_BADGE_BG));
                uc_ui_text(r.x + r.w - 16, y + 20, num, uc_col(UC_C_BADGE_FG));
            }
        }
        if (i == UC_VIEW_SCM) {
            int k, ch = 0;
            for (k = 0; k < uc_doc_count(); k++) if (uc_doc_at(k)->dirty) ch++;
            (void)ch;
        }
        y += ACT_ICON + 6;
    }
    /* the settings gear pinned to the bottom */
    if (showfocus && g_act_focus == UC_VIEW_N)
        focus_ring(r.x + 2, r.y + r.h - 35, r.w - 5, 28,
                   uc_col(UC_C_ACTIVITY_BG));
    icon_gear(r.x + (r.w - 22) / 2, r.y + r.h - 32, 22, uc_col(UC_C_ACTIVITY_DIM));
}

/* Up/Down walk the icons, Enter or Space opens one, Escape hands focus back to
 * the editor.  Home and End because a list of eight that cannot be jumped is a
 * list somebody arrows through eight times. */
int uc_activity_key(int key, int mods)
{
    int last = UC_VIEW_N;               /* inclusive: the gear is the last one */
    (void)mods;
    switch (key) {
    case UI_KEY_UP:
        g_act_focus = g_act_focus > 0 ? g_act_focus - 1 : last;
        return 1;
    case UI_KEY_DOWN:
        g_act_focus = g_act_focus < last ? g_act_focus + 1 : 0;
        return 1;
    case UI_KEY_HOME: g_act_focus = 0;    return 1;
    case UI_KEY_END:  g_act_focus = last; return 1;
    case UI_KEY_ESC:
        uc_focus(UC_F_EDITOR);
        return 1;
    case UI_KEY_ENTER:
    case ' ':
        if (g_act_focus == UC_VIEW_N) uc_cmd_run("workbench.action.openSettingsJson");
        /* uc_show_view rather than uc_toggle_sidebar: arriving here by keyboard
         * and pressing Enter means "show me this", and the three-state toggle
         * would CLOSE the view whenever it was already the current one - so the
         * first Enter after F6 would hide the side bar. */
        else uc_show_view(g_act_focus);
        return 1;
    default: break;
    }
    return 0;
}

int uc_activity_hit(UcRect r, int x, int y)
{
    int i, ty = r.y + 4;
    if (x < r.x || x >= r.x + r.w) return -1;
    if (y >= r.y + r.h - 36) return -2;                 /* the gear */
    for (i = 0; i < UC_VIEW_N; i++) {
        if (y >= ty && y < ty + ACT_ICON) return i;
        ty += ACT_ICON + 6;
    }
    return -1;
}

/* ---- explorer ------------------------------------------------------------------ */
#define EXP_MAX 220
typedef struct {
    char name[UC_NAME_MAX];
    char dir[UC_PATH_MAX];
    unsigned char isdir, depth, open;
} ExpRow;
static ExpRow g_exp[EXP_MAX];
static int    g_nexp, g_expsel, g_expscroll;
static char   g_open_dir[12][UC_PATH_MAX];
static int    g_nopen;

static int dir_is_open(const char *path)
{
    int i;
    for (i = 0; i < g_nopen; i++) if (!strcmp(g_open_dir[i], path)) return 1;
    return 0;
}

static void dir_toggle(const char *path)
{
    int i;
    for (i = 0; i < g_nopen; i++)
        if (!strcmp(g_open_dir[i], path)) {
            int k;
            for (k = i; k < g_nopen - 1; k++) uc_scpy(g_open_dir[k], g_open_dir[k+1], UC_PATH_MAX);
            g_nopen--;
            return;
        }
    if (g_nopen < 12) uc_scpy(g_open_dir[g_nopen++], path, UC_PATH_MAX);
}

/* exp_walk RECURSES into open folders, so its listing buffer is heap, not
 * stack: five nested levels of a 3.5 KB local would be 17 KB of kernel stack
 * for a file tree. */
static void exp_walk(const char *dir, int depth)
{
    char (*names)[UC_NAME_MAX];
    unsigned char *isdir;
    int n, i;
    if (depth > 5 || g_nexp >= EXP_MAX) return;
    names = (char (*)[UC_NAME_MAX])malloc((unsigned long)EXP_MAX * UC_NAME_MAX);
    if (!names) return;
    isdir = (unsigned char *)malloc(EXP_MAX);
    if (!isdir) { free(names); return; }
    n = uc_list_dir(UC.ws_vol, dir, names, isdir, EXP_MAX);
    if (n > EXP_MAX) n = EXP_MAX;
    /* directories first, then files, each alphabetical - the order every file
     * tree uses, and the one that makes a long listing scannable */
    {
        int pass;
        for (pass = 0; pass < 2; pass++) {
            for (i = 0; i < n && g_nexp < EXP_MAX; i++) {
                char full[UC_PATH_MAX];
                int isd = isdir[i];
                if (!names[i][0] || names[i][0] == '.') continue;
                uc_path_join(full, sizeof full, dir, names[i]);
                if ((pass == 0) != (isd != 0)) continue;
                uc_scpy(g_exp[g_nexp].name, names[i], sizeof g_exp[0].name);
                uc_scpy(g_exp[g_nexp].dir, dir, sizeof g_exp[0].dir);
                g_exp[g_nexp].isdir = (unsigned char)isd;
                g_exp[g_nexp].depth = (unsigned char)depth;
                g_exp[g_nexp].open = (unsigned char)(isd && dir_is_open(full));
                g_nexp++;
                if (isd && dir_is_open(full)) exp_walk(full, depth + 1);
            }
        }
    }
    free(names);
    free(isdir);
}

void uc_explorer_refresh(void)
{
    g_nexp = 0;
    exp_walk(UC.ws_dir, 0);
    if (g_expsel >= g_nexp) g_expsel = g_nexp ? g_nexp - 1 : 0;
}

void uc_explorer_reveal(UcDoc *d)
{
    int i;
    if (!d) return;
    for (i = 0; i < g_nexp; i++)
        if (!strcmp(g_exp[i].name, d->name) && !strcmp(g_exp[i].dir, d->dir)) {
            g_expsel = i;
            return;
        }
}

/* ---- search view ----------------------------------------------------------------
 * Workspace-wide search (UCD-12).  Three things make this more than a loop:
 *
 * IT RECURSES, so it searches the project rather than its top directory - and
 * therefore has to skip the directories that are not the project.  A hit needs
 * to name a FOLDER as well as a file, which is why hits point at a path in a
 * pool rather than carrying a bare file name; a name alone could not be opened
 * from a subdirectory, which is the bug the flat version had.
 *
 * IT RUNS IN SLICES, a few files per frame from uc_search_tick(), because a
 * synchronous walk of a real tree is seconds long and the editor is supposed
 * to stay live through it.  That also makes Escape a real cancel rather than a
 * request nobody is listening for.
 *
 * IT GROUPS BY FILE, which needs a row model: the list on screen is headers
 * and hits interleaved, so selection and clicks index ROWS, not hits. */
#define SR_MAX     200                  /* hits kept                        */
#define SR_FILES   400                  /* files the walk will queue        */
#define SR_POOL    24576                /* their relative paths             */
#define SR_ROWS    (SR_MAX + 64)
#define SR_SLICE   4                    /* files scanned per frame          */

typedef struct { int f; int line; char text[80]; } SearchHit;
enum { SROW_FILE = 0, SROW_HIT };

static SearchHit g_hit[SR_MAX];
static int  g_nhit, g_hitsel, g_hitscroll, g_hitfiles;
static char g_query[80];
static int  g_qlen;

static char g_fpool[SR_POOL];           /* "src\\app\\main.c", NUL-separated */
static int  g_fpooln;
static int  g_foff[SR_FILES];
static int  g_nfiles, g_fileat, g_searching, g_truncated;
static char g_needle[80];

static struct { unsigned char kind; int ref; } g_row[SR_ROWS];
static int g_nrow;

static const char *file_path(int f)
{
    return (f >= 0 && f < g_nfiles) ? g_fpool + g_foff[f] : "";
}

/* Directories that are never the project.  Dotted names are already skipped
 * by the walk, which covers .git and .cache; these are the ones that are not
 * hidden and are still someone else's bytes.  A search that returns 4000 hits
 * from node_modules has answered a question nobody asked. */
static int skip_dir(const char *name)
{
    static const char *kSkip[] = {
        "node_modules", "build", "dist", "out", "obj", "target",
        "vendor", "__pycache__", "coverage", 0
    };
    int i;
    for (i = 0; kSkip[i]; i++) if (uc_ieq(name, kSkip[i])) return 1;
    return 0;
}

/* Queue every file under `dir`, depth-first.  Directories cost a listing;
 * files cost only their path, so the expensive half (reading and scanning)
 * stays in the sliced pass. */
static void search_walk(const char *dir, int depth)
{
    char (*names)[UC_NAME_MAX];
    unsigned char *isdir;
    int n, i;
    if (depth > 8 || g_nfiles >= SR_FILES) return;
    names = (char (*)[UC_NAME_MAX])malloc((unsigned long)EXP_MAX * UC_NAME_MAX);
    if (!names) return;
    isdir = (unsigned char *)malloc(EXP_MAX);
    if (!isdir) { free(names); return; }
    n = uc_list_dir(UC.ws_vol, dir, names, isdir, EXP_MAX);
    if (n > EXP_MAX) n = EXP_MAX;
    for (i = 0; i < n; i++) {
        char full[UC_FULL_MAX];
        int len;
        if (!names[i][0] || names[i][0] == '.') continue;
        uc_path_join(full, sizeof full, dir, names[i]);
        if (isdir[i]) {
            if (!skip_dir(names[i])) search_walk(full, depth + 1);
            continue;
        }
        if (g_nfiles >= SR_FILES) { g_truncated = 1; break; }
        len = (int)strlen(full);
        if (g_fpooln + len + 1 > SR_POOL) { g_truncated = 1; break; }
        g_foff[g_nfiles++] = g_fpooln;
        memcpy(g_fpool + g_fpooln, full, (unsigned long)len + 1);
        g_fpooln += len + 1;
    }
    free(isdir);
    free(names);
}

static void rows_rebuild(void)
{
    int i, last = -1;
    g_nrow = 0;
    for (i = 0; i < g_nhit && g_nrow < SR_ROWS - 1; i++) {
        if (g_hit[i].f != last) {
            g_row[g_nrow].kind = SROW_FILE;
            g_row[g_nrow].ref = g_hit[i].f;
            g_nrow++;
            last = g_hit[i].f;
        }
        g_row[g_nrow].kind = SROW_HIT;
        g_row[g_nrow].ref = i;
        g_nrow++;
    }
}

void uc_search_cancel(void)
{
    if (!g_searching) return;
    g_searching = 0;
    uc_repaint();
}

void uc_search_run(const char *needle)
{
    g_nhit = 0;
    g_hitfiles = 0;
    g_nrow = 0;
    g_hitsel = 0;
    g_hitscroll = 0;
    g_nfiles = 0;
    g_fpooln = 0;
    g_fileat = 0;
    g_truncated = 0;
    g_searching = 0;
    if (!needle || !needle[0]) { uc_repaint(); return; }
    uc_scpy(g_needle, needle, sizeof g_needle);
    /* keep the view's box in step with whoever started this - the terminal's
     * `find` opens the Search view, and an empty box above its own results
     * reads as a bug */
    if (needle != g_query) {
        uc_scpy(g_query, needle, sizeof g_query);
        g_qlen = (int)strlen(g_query);
    }
    search_walk(UC.ws_dir, 0);
    g_searching = g_nfiles > 0;
    uc_repaint();
}

/* ---- results from somewhere other than a text search (UCD-26) --------------
 * "Find all references" wants exactly what the Search view already is: hits
 * grouped by file, with a line of context, that open where they point.  Giving
 * references their own panel would have meant a second scroll model, a second
 * click handler and a second set of row arithmetic, all to show the same shape
 * of answer.  These three calls fill the same model from outside.
 *
 * The view stays labelled with whatever `label` says, so it is clear the rows
 * are not the result of the text in the search box - which is still sitting
 * there saying something else. */
void uc_results_begin(const char *label)
{
    uc_search_cancel();
    g_nhit = 0;
    g_hitfiles = 0;
    g_nrow = 0;
    g_hitsel = 0;
    g_hitscroll = 0;
    g_nfiles = 0;
    g_fpooln = 0;
    g_fileat = 0;
    g_truncated = 0;
    g_searching = 0;
    uc_scpy(g_query, label ? label : "", sizeof g_query);
    g_qlen = (int)strlen(g_query);
    g_needle[0] = 0;
}

int uc_results_add(const char *rel, int line, const char *text)
{
    int f = -1, i, len;
    if (!rel || !rel[0] || g_nhit >= SR_MAX) return 0;
    for (i = 0; i < g_nfiles; i++)
        if (!strcmp(file_path(i), rel)) { f = i; break; }
    if (f < 0) {
        if (g_nfiles >= SR_FILES) { g_truncated = 1; return 0; }
        len = (int)strlen(rel);
        if (g_fpooln + len + 1 > SR_POOL) { g_truncated = 1; return 0; }
        g_foff[g_nfiles] = g_fpooln;
        memcpy(g_fpool + g_fpooln, rel, (unsigned long)len + 1);
        g_fpooln += len + 1;
        f = g_nfiles++;
        g_hitfiles++;
    }
    g_hit[g_nhit].f = f;
    g_hit[g_nhit].line = line;
    uc_scpy(g_hit[g_nhit].text, text ? text : "", sizeof g_hit[0].text);
    g_nhit++;
    return 1;
}

void uc_results_end(void)
{
    rows_rebuild();
    uc_show_view(UC_VIEW_SEARCH);
    uc_repaint();
}

int uc_results_count(void) { return g_nhit; }
const char *uc_results_path(int i)
{ return (i >= 0 && i < g_nhit) ? file_path(g_hit[i].f) : ""; }
int uc_results_line(int i) { return (i >= 0 && i < g_nhit) ? g_hit[i].line : 0; }
const char *uc_results_text(int i)
{ return (i >= 0 && i < g_nhit) ? g_hit[i].text : ""; }

/* One slice.  Called every frame; does nothing at all unless a search is
 * running, so the cost when idle is a load and a branch. */
void uc_search_tick(void)
{
    int slice, max = uc_cfg_int("search.maxResults");
    if (!g_searching) return;
    for (slice = 0; slice < SR_SLICE && g_fileat < g_nfiles; slice++) {
        const char *rel = file_path(g_fileat);
        char *src = 0;
        long len = 0;
        int line = 1, k, found_here = 0, nl = (int)strlen(g_needle);
        g_fileat++;
        if (uno_fs_size(UC.ws_vol, rel) > 512L * 1024) continue;
        if (!uc_read_file(UC.ws_vol, rel, &src, &len)) continue;
        /* skip binaries: a NUL in the first kilobyte.  Without this the first
         * hit for any common word is inside a 700 KB TrueType font, which is
         * both useless and the only result anybody sees. */
        {
            int probe = len < 1024 ? (int)len : 1024, b, bin = 0;
            for (b = 0; b < probe; b++) if (!src[b]) { bin = 1; break; }
            if (bin) { free(src); continue; }
        }
        for (k = 0; k < (int)len && g_nhit < max && g_nhit < SR_MAX; k++) {
            int s, e, t;
            if (src[k] == '\n') { line++; continue; }
            if (src[k] != g_needle[0]) continue;
            if (strncmp(src + k, g_needle, (unsigned long)nl)) continue;
            s = k; e = k;
            while (s > 0 && src[s-1] != '\n') s--;
            while (e < (int)len && src[e] != '\n') e++;
            g_hit[g_nhit].f = g_fileat - 1;
            g_hit[g_nhit].line = line;
            for (t = 0; t < (int)sizeof g_hit[0].text - 1 && s + t < e; t++)
                g_hit[g_nhit].text[t] = src[s + t] == '\t' ? ' ' : src[s + t];
            g_hit[g_nhit].text[t] = 0;
            g_nhit++;
            found_here = 1;
            /* one hit per line: the row shows the whole line anyway, and ten
             * rows for ten matches on one line is what makes a search result
             * list unreadable.  Resume at the newline so `line` still counts. */
            k = e - 1;
        }
        if (found_here) g_hitfiles++;
        free(src);
        if (g_nhit >= max || g_nhit >= SR_MAX) {
            g_truncated = 1;
            g_fileat = g_nfiles;               /* the cap ends the search    */
            break;
        }
    }
    if (g_fileat >= g_nfiles) g_searching = 0;
    rows_rebuild();
    uc_repaint();
}

/* "src\\app\\main.c" -> ("src\\app", "main.c"), which is how the editor
 * addresses a file.  Every road out of the results list needs it. */
static void search_split(const char *rel, char *dir, int dcap,
                         char *name, int ncap)
{
    int cut = -1, i;
    for (i = 0; rel[i]; i++) if (rel[i] == '\\' || rel[i] == '/') cut = i;
    if (cut >= 0) {
        int n = cut < dcap - 1 ? cut : dcap - 1;
        memcpy(dir, rel, (unsigned long)n);
        dir[n] = 0;
        uc_scpy(name, rel + cut + 1, ncap);
    } else {
        dir[0] = 0;
        uc_scpy(name, rel, ncap);
    }
}

/* Open what row `k` points at: a hit at its line, a file header at its top. */
static void search_open_row(int k)
{
    const char *rel;
    char dir[UC_PATH_MAX], name[UC_NAME_MAX];
    int line = 1;
    if (k < 0 || k >= g_nrow) return;
    rel = file_path(g_row[k].kind == SROW_HIT ? g_hit[g_row[k].ref].f
                                              : g_row[k].ref);
    if (g_row[k].kind == SROW_HIT) line = g_hit[g_row[k].ref].line;
    search_split(rel, dir, sizeof dir, name, sizeof name);
    /* Through the navigation stack, so Alt+Left comes back here (UCD-26).
     * Opening a result IS a jump, and a jump you cannot return from is the
     * reason people keep the previous file's tab pinned in their head. */
    uc_nav_goto(UC.ws_vol, dir, name, line - 1, 0);
}

/* ---- replace (UCD-13) -------------------------------------------------------
 * Replacements go through the DOCUMENT, not through the file: uc_replace_range
 * is the one edit primitive, so a replacement is undoable, the explorer sees
 * the file as modified, and an open editor showing that file updates rather
 * than going stale behind a rewritten disk copy.
 *
 * ONE UNDO STEP PER FILE, which is what uc_begin_group() buys - a Replace All
 * that took thirty presses of Ctrl+Z to reverse would be a trap, not a
 * feature.  The occurrences are walked BACKWARDS so that replacing one cannot
 * move the offset of another that has not been reached yet.
 *
 * The file is left OPEN AND DIRTY rather than saved.  A cross-file replace is
 * the most alarming thing this editor can do, and the version you can still
 * undo and look at is the one worth handing back. */
static char g_repl[80];
static int  g_rlen, g_rfield;          /* g_rfield: 1 = the replace box     */

static int replace_in_file(int f, int only_line)
{
    char dir[UC_PATH_MAX], name[UC_NAME_MAX];
    const char *rel = file_path(f);
    int nl = (int)strlen(g_needle), n = 0, di, k;
    UcDoc *d;
    if (!nl || f < 0) return 0;
    search_split(rel, dir, sizeof dir, name, sizeof name);
    di = uc_doc_open(UC.ws_vol, dir, name);
    d = uc_doc_at(di);
    if (!d) return 0;

    uc_begin_group(d);
    for (k = d->len - nl; k >= 0; k--) {
        if (strncmp(d->text + k, g_needle, (unsigned long)nl)) continue;
        if (only_line > 0 && uc_line_of(d, k) != only_line - 1) continue;
        uc_replace_range(d, k, k + nl, g_rlen ? g_repl : 0, g_rlen);
        n++;
        k -= nl - 1;                    /* do not match inside what was put */
        if (k < 0) break;
    }
    uc_end_group(d);
    return n;
}

/* Replace at the selected row: one hit, or a whole file from its header. */
static void search_replace_row(int k)
{
    int n;
    char msg[80], num[16];
    if (k < 0 || k >= g_nrow || !g_needle[0]) return;
    if (g_row[k].kind == SROW_HIT)
        n = replace_in_file(g_hit[g_row[k].ref].f, g_hit[g_row[k].ref].line);
    else
        n = replace_in_file(g_row[k].ref, 0);
    uc_itoa(num, n);
    uc_scpy(msg, num, sizeof msg);
    uc_scat(msg, n == 1 ? " replacement" : " replacements", sizeof msg);
    uc_notify(msg, UC_SEV_INFO);
    uc_search_run(g_query);            /* the results must match reality    */
}

void uc_search_replace_all(void)
{
    int i, files = 0, total = 0, last = -1;
    char msg[110], num[16];
    if (!g_needle[0] || !g_nhit) {
        uc_notify("Nothing to replace - search first", UC_SEV_WARN);
        return;
    }
    /* every file with a hit, once - the hits are in file order, so a change
     * of file index is a new file */
    for (i = 0; i < g_nhit; i++) {
        if (g_hit[i].f == last) continue;
        last = g_hit[i].f;
        /* UC_DOC_MAX editors exist; past that, stop and SAY so rather than
         * silently replacing in some files and not others */
        if (uc_doc_count() >= UC_DOC_MAX) {
            uc_notify("Too many files at once - replace by file instead",
                      UC_SEV_WARN);
            break;
        }
        total += replace_in_file(last, 0);
        files++;
    }
    uc_itoa(num, total);
    uc_scpy(msg, num, sizeof msg);
    uc_scat(msg, total == 1 ? " replacement in " : " replacements in ", sizeof msg);
    uc_itoa(num, files);
    uc_scat(msg, num, sizeof msg);
    uc_scat(msg, files == 1 ? " file - each one undo step" :
                              " files - each one undo step", sizeof msg);
    uc_notify(msg, UC_SEV_INFO);
    uc_search_run(g_query);
}

/* ---- side bar ------------------------------------------------------------------- */
static const char *view_title(int v)
{
    switch (v) {
    case UC_VIEW_EXPLORER:   return "EXPLORER";
    case UC_VIEW_SEARCH:     return "SEARCH";
    case UC_VIEW_SCM:        return "SOURCE CONTROL";
    case UC_VIEW_RUN:        return "RUN AND DEBUG";
    case UC_VIEW_EXTENSIONS: return "EXTENSIONS";
    case UC_VIEW_ASSIST:     return "CHAT";
    default: return "";
    }
}

static void sidebar_explorer(UcRect r)
{
    int i, rh = row_h(), y = r.y, rows = r.h / rh;
    char head[40];
    uc_scpy(head, UC.ws_dir[0] ? UC.ws_dir : uno_fs_volume_name(UC.ws_vol), sizeof head);
    uc_upper(head);
    fb_fill_rect(r.x, y, r.w, rh, uc_col(UC_C_SIDEBAR_SECT));
    uc_ui_text(r.x + 8, y + 4, head, uc_col(UC_C_SIDEBAR_FG));
    y += rh;
    rows--;
    if (g_expsel < g_expscroll) g_expscroll = g_expsel;
    if (g_expsel >= g_expscroll + rows) g_expscroll = g_expsel - rows + 1;
    for (i = 0; i < rows; i++) {
        int k = g_expscroll + i;
        int ry = y + i * rh, ind;
        ExpRow *e;
        char label[24];
        if (k >= g_nexp) break;
        e = &g_exp[k];
        ind = r.x + 8 + e->depth * uc_cfg_int("workbench.tree.indent");
        if (k == g_expsel)
            fb_fill_rect(r.x, ry, r.w, rh,
                         UC.focus == UC_F_SIDEBAR ? uc_col(UC_C_LIST_SEL_BG)
                                                  : uc_col(UC_C_LIST_INACTIVE_BG));
        if (e->isdir) {
            /* a triangle, open or closed */
            int tx = ind, ty = ry + rh / 2, j;
            for (j = 0; j < 4; j++)
                if (e->open) fb_hline(tx + 1, ty - 2 + j, 7 - j * 2, uc_col(UC_C_SIDEBAR_FG));
                else fb_vline(tx + 2 + j, ty - 4 + j, 8 - j * 2, uc_col(UC_C_SIDEBAR_FG));
            ind += 12;
        }
        uc_scpy(label, e->name, sizeof label);
        {
            UcDoc *d = uc_doc_active();
            int is_open = d && !strcmp(d->name, e->name) && !strcmp(d->dir, e->dir);
            fb_px c = e->isdir ? uc_col(UC_C_SIDEBAR_FG)
                               : (is_open ? uc_col(UC_C_LIST_SEL_FG) : uc_col(UC_C_SIDEBAR_FG));
            int k2, mod = 0;
            for (k2 = 0; k2 < uc_doc_count(); k2++) {
                UcDoc *dd = uc_doc_at(k2);
                if (dd->dirty && !strcmp(dd->name, e->name) && !strcmp(dd->dir, e->dir)) mod = 1;
            }
            if (mod) c = uc_col(UC_C_GIT_MODIFIED);
            fb_set_clip(r.x, ry, r.w - 4, rh);
            uc_ui_text_fit(ind + 2, ry + 4, label, r.x + r.w - ind - 10, c);
            fb_reset_clip();
        }
    }
    if (!g_nexp)
        uc_ui_text(r.x + 10, y + 6, "This folder is empty", uc_col(UC_C_BREADCRUMB_FG));
}

static void sidebar_search(UcRect r)
{
    int rh = row_h(), y = r.y + 6, i, rows;
    UcRect f;
    char summary[64], num[16];
    f = (UcRect){ r.x + 8, y, r.w - 16, uc_ui_h() + 8 };
    fb_fill_rect(f.x, f.y, f.w, f.h, uc_col(UC_C_INPUT_BG));
    fb_frame_rect(f.x, f.y, f.w, f.h,
                  UC.focus == UC_F_SIDEBAR ? uc_col(UC_C_FOCUS_BORDER)
                                           : uc_col(UC_C_INPUT_BORDER));
    if (g_qlen) uc_ui_text(f.x + 5, f.y + 4, g_query, uc_col(UC_C_INPUT_FG));
    else uc_ui_text(f.x + 5, f.y + 4, "Search", uc_col(UC_C_INPUT_PLACEHOLDER));
    /* the REPLACE box under it (UCD-13); Tab moves between the two */
    y += f.h + 4;
    {
        UcRect rp = (UcRect){ r.x + 8, y, r.w - 16, uc_ui_h() + 8 };
        fb_fill_rect(rp.x, rp.y, rp.w, rp.h, uc_col(UC_C_INPUT_BG));
        fb_frame_rect(rp.x, rp.y, rp.w, rp.h,
                      (UC.focus == UC_F_SIDEBAR && g_rfield)
                          ? uc_col(UC_C_FOCUS_BORDER) : uc_col(UC_C_INPUT_BORDER));
        if (g_rlen) uc_ui_text(rp.x + 5, rp.y + 4, g_repl, uc_col(UC_C_INPUT_FG));
        else uc_ui_text(rp.x + 5, rp.y + 4, "Replace (Tab to reach, Enter to apply)",
                        uc_col(UC_C_INPUT_PLACEHOLDER));
        y += rp.h + 6;
    }
    if (g_searching) {
        /* PROGRESS, not a spinner: a tree that takes ten seconds should say
         * how far in it is, and Escape should visibly be an option */
        uc_scpy(summary, "searching ", sizeof summary);
        uc_itoa(num, g_fileat);
        uc_scat(summary, num, sizeof summary);
        uc_scat(summary, "/", sizeof summary);
        uc_itoa(num, g_nfiles);
        uc_scat(summary, num, sizeof summary);
        uc_scat(summary, " files - Esc stops", sizeof summary);
        uc_ui_text(r.x + 10, y, summary, uc_col(UC_C_BREADCRUMB_FG));
    } else if (g_qlen) {
        uc_itoa(num, g_nhit);
        uc_scpy(summary, num, sizeof summary);
        uc_scat(summary, g_nhit == 1 ? " result in " : " results in ", sizeof summary);
        uc_itoa(num, g_hitfiles);
        uc_scat(summary, num, sizeof summary);
        uc_scat(summary, g_hitfiles == 1 ? " file" : " files", sizeof summary);
        if (g_truncated) uc_scat(summary, " (capped)", sizeof summary);
        uc_ui_text(r.x + 10, y, summary, uc_col(UC_C_BREADCRUMB_FG));
    }
    y += rh;
    rows = (r.y + r.h - y) / rh;
    if (g_hitsel < g_hitscroll) g_hitscroll = g_hitsel;
    if (g_hitsel >= g_hitscroll + rows) g_hitscroll = g_hitsel - rows + 1;
    if (g_hitscroll < 0) g_hitscroll = 0;
    for (i = 0; i < rows; i++) {
        int k = g_hitscroll + i, ry = y + i * rh;
        if (k >= g_nrow) break;
        if (k == g_hitsel) fb_fill_rect(r.x, ry, r.w, rh, uc_col(UC_C_LIST_SEL_BG));
        fb_set_clip(r.x, ry, r.w - 4, rh);
        if (g_row[k].kind == SROW_FILE) {
            /* the file header: the path, once, above its own hits */
            uc_ui_text_fit(r.x + 6, ry + 4, file_path(g_row[k].ref),
                           r.w - 12, uc_col(UC_C_SIDEBAR_TITLE));
        } else {
            SearchHit *h = &g_hit[g_row[k].ref];
            uc_itoa(num, h->line);
            uc_ui_text(r.x + 14, ry + 4, num, uc_col(UC_C_LIST_HIGHLIGHT));
            uc_ui_text(r.x + 14 + uc_ui_text_w(num) + 8, ry + 4, h->text,
                       uc_col(UC_C_SIDEBAR_FG));
        }
        fb_reset_clip();
    }
}

/* ---- source control (UCD-31) -----------------------------------------------
 *
 * Two sections, because git has two: what is STAGED and what is merely
 * changed. A file can be in both at once - staged edits with newer unstaged
 * ones on top - and it gets a row in each, which is what `git status` means
 * and what makes "stage" and "unstage" separate acts rather than a toggle.
 *
 * The button on each row is the ACTION, not the state: a row under Changes
 * offers to stage it, a row under Staged Changes offers to take it back.
 */
static int g_scmscroll, g_scmsel = -1;

typedef struct { short idx; unsigned char staged; } ScmRow;
#define SCM_ROWS 512
static ScmRow g_scmrow[SCM_ROWS];
static int    g_nscmrow;

/* One flat list of rows, so the hit test and the painter agree by
 * construction rather than by both being written the same way twice. */
static void scm_rows(void)
{
    int i;
    g_nscmrow = 0;
    for (i = 0; i < uc_scm_changes() && g_nscmrow < SCM_ROWS; i++) {
        const UcScmEntry *e = uc_scm_change(i);
        if (e && e->x != ' ' && e->x != '?') {
            g_scmrow[g_nscmrow].idx = (short)i;
            g_scmrow[g_nscmrow].staged = 1;
            g_nscmrow++;
        }
    }
    for (i = 0; i < uc_scm_changes() && g_nscmrow < SCM_ROWS; i++) {
        const UcScmEntry *e = uc_scm_change(i);
        if (e && (e->y != ' ' || e->x == '?')) {
            g_scmrow[g_nscmrow].idx = (short)i;
            g_scmrow[g_nscmrow].staged = 0;
            g_nscmrow++;
        }
    }
}

/* The last path component, which is what a narrow panel has room for. */
static const char *leaf_of(const char *p)
{
    const char *s = p;
    for (; *p; p++) if (*p == '/' || *p == '\\') s = p + 1;
    return s;
}

/* Asked for once when the panel comes into view, and again after anything
 * that changes the repository.  Not on a timer: until file watching lands
 * (UCD-41) there is nothing to notice a change made outside the editor, and a
 * poll that spawns two git children a second to find that out almost never is
 * a worse trade than a Refresh command. */
static int g_scm_shown;

static void sidebar_scm(UcRect r)
{
    int rh = row_h(), y = r.y + 4, i, shown = 0, was_staged = -1;
    fb_px dim = uc_col(UC_C_BREADCRUMB_FG);

    if (!g_scm_shown) { g_scm_shown = 1; uc_scm_status_refresh(); }

    if (!uc_scm_repo()) {
        uc_ui_text(r.x + 8, y, "SOURCE CONTROL", uc_col(UC_C_SIDEBAR_TITLE));
        y += rh + 6;
        uc_ui_text(r.x + 10, y, "No git repository here.", dim);
        y += rh + 6;
        uc_ui_text(r.x + 10, y, "The gutter still marks what", dim);
        y += rh;
        uc_ui_text(r.x + 10, y, "changed since the file was", dim);
        y += rh;
        uc_ui_text(r.x + 10, y, "opened or last saved.", dim);
        return;
    }

    uc_ui_text(r.x + 8, y, uc_scm_branch_name(), uc_col(UC_C_SIDEBAR_TITLE));
    if (uc_scm_busy()) uc_ui_text(r.x + r.w - 60, y, "working", dim);
    y += rh + 4;

    scm_rows();
    if (!g_nscmrow) {
        uc_ui_text(r.x + 10, y, "No changes.", dim);
        return;
    }
    for (i = g_scmscroll; i < g_nscmrow && y + rh <= r.y + r.h; i++) {
        const UcScmEntry *e = uc_scm_change(g_scmrow[i].idx);
        int staged = g_scmrow[i].staged;
        char letter[2];
        if (!e) continue;
        if (staged != was_staged) {
            uc_ui_text(r.x + 8, y, staged ? "STAGED CHANGES" : "CHANGES",
                       uc_col(UC_C_SIDEBAR_TITLE));
            y += rh;
            was_staged = staged;
            if (y + rh > r.y + r.h) break;
        }
        if (i == g_scmsel)
            fb_fill_rect(r.x, y, r.w, rh, uc_col(UC_C_LIST_SEL_BG));
        letter[0] = staged ? e->x : (e->x == '?' ? '?' : e->y);
        letter[1] = 0;
        uc_ui_text_fit(r.x + 16, y, leaf_of(e->path), r.w - 62,
                       letter[0] == 'D' ? uc_col(UC_C_GIT_DELETED) :
                       letter[0] == '?' || letter[0] == 'A'
                           ? uc_col(UC_C_GIT_ADDED)
                           : uc_col(UC_C_GIT_MODIFIED));
        uc_ui_text(r.x + r.w - 34, y, staged ? "-" : "+", dim);
        uc_ui_text(r.x + r.w - 18, y, letter, dim);
        y += rh;
        shown++;
    }
    (void)shown;
}

/* The row the panel is pointing at, for the commands. */
int uc_scm_sel_row(int *staged)
{
    scm_rows();
    if (g_scmsel < 0 || g_scmsel >= g_nscmrow) return -1;
    if (staged) *staged = g_scmrow[g_scmsel].staged;
    return g_scmrow[g_scmsel].idx;
}

static void sidebar_run(UcRect r)
{
    int i, rh = row_h(), y = r.y + 4;
    uc_ui_text(r.x + 8, y, "RUN", uc_col(UC_C_SIDEBAR_TITLE));
    y += rh + 4;
    if (!uc_launch_count()) {
        uc_ui_text(r.x + 10, y, "No launch.json.", uc_col(UC_C_BREADCRUMB_FG));
        y += rh;
        uc_ui_text(r.x + 10, y, "F5 runs the active file:", uc_col(UC_C_BREADCRUMB_FG));
        y += rh;
        uc_ui_text(r.x + 10, y, ".PY through PYRT, .UNO", uc_col(UC_C_BREADCRUMB_FG));
        y += rh;
        uc_ui_text(r.x + 10, y, "as an app.", uc_col(UC_C_BREADCRUMB_FG));
        y += rh + 6;
    }
    for (i = 0; i < uc_launch_count(); i++) {
        uc_ui_text(r.x + 14, y, uc_launch_name(i), uc_col(UC_C_SIDEBAR_FG));
        y += rh;
    }
    y += 6;
    uc_ui_text(r.x + 8, y, "TASKS", uc_col(UC_C_SIDEBAR_TITLE));
    y += rh + 2;
    for (i = 0; i < uc_tasks_count(); i++) {
        uc_ui_text(r.x + 14, y, uc_task_label(i), uc_col(UC_C_SIDEBAR_FG));
        y += rh;
    }
    if (!uc_tasks_count())
        uc_ui_text(r.x + 10, y, "No tasks.json.", uc_col(UC_C_BREADCRUMB_FG));
}

static int g_extsel;

static void sidebar_ext(UcRect r)
{
    int i, rh = row_h(), y = r.y + 4;
    char line[60];
    uc_ui_text(r.x + 8, y, "INSTALLED", uc_col(UC_C_SIDEBAR_TITLE));
    y += rh + 2;
    for (i = 0; i < uc_ext_count(); i++) {
        UcExt *e = uc_ext_at(i);
        fb_px c = e->broken ? uc_col(UC_C_ERROR_FG)
                            : (e->enabled ? uc_col(UC_C_SIDEBAR_FG)
                                          : uc_col(UC_C_BREADCRUMB_FG));
        if (i == g_extsel) fb_fill_rect(r.x, y - 2, r.w, rh * 2 + 2, uc_col(UC_C_LIST_SEL_BG));
        fb_set_clip(r.x, y - 2, r.w - 4, rh * 2 + 2);
        {
            /* the right-hand badge ("25 ms" / "disabled") is laid out first,
             * so the name and the description are fitted to what is left */
            int right = r.w - 16;
            if (e->activated || !e->enabled) right -= 64;
            uc_ui_text_fit(r.x + 10, y, e->name[0] ? e->name : e->id,
                           right - 60, c);
            {
                int w = uc_ui_text_w(e->name[0] ? e->name : e->id);
                if (w > right - 60) w = right - 60;
                uc_ui_text(r.x + 16 + w, y, e->version, uc_col(UC_C_BREADCRUMB_FG));
            }
            uc_scpy(line, e->broken ? e->err : e->desc, sizeof line);
            uc_ui_text_fit(r.x + 10, y + rh - 2, line, r.w - 20,
                           e->broken ? uc_col(UC_C_ERROR_FG)
                                     : uc_col(UC_C_BREADCRUMB_FG));
        }
        if (e->activated) {
            char ms[16];
            uc_itoa(ms, (long)e->act_ms);
            uc_scat(ms, " ms", sizeof ms);
            uc_ui_text(r.x + r.w - uc_ui_text_w(ms) - 8, y, ms, uc_col(UC_C_LIST_HIGHLIGHT));
        } else if (!e->enabled) {
            uc_ui_text(r.x + r.w - 60, y, "disabled", uc_col(UC_C_BREADCRUMB_FG));
        }
        fb_reset_clip();
        y += rh * 2 + 4;
        if (y > r.y + r.h - rh) break;
    }
    if (!uc_ext_count()) {
        uc_ui_text(r.x + 10, y, "No extensions installed.", uc_col(UC_C_BREADCRUMB_FG));
        y += rh + 6;
        uc_ui_text(r.x + 10, y, "Drop a folder into EXT\\ with", uc_col(UC_C_BREADCRUMB_FG));
        y += rh;
        uc_ui_text(r.x + 10, y, "a PACKAGE.JSN manifest, then", uc_col(UC_C_BREADCRUMB_FG));
        y += rh;
        uc_ui_text(r.x + 10, y, "run Developer: Reload Extensions.", uc_col(UC_C_BREADCRUMB_FG));
    } else {
        y = r.y + r.h - rh * 2;
        uc_ui_text(r.x + 10, y, "Enter: enable/disable", uc_col(UC_C_BREADCRUMB_FG));
        uc_ui_text(r.x + 10, y + rh - 2, "Ctrl+R: reload all", uc_col(UC_C_BREADCRUMB_FG));
    }
}

void uc_sidebar_draw(UcRect r)
{
    UcRect body;
    int th = row_h() + 4;
    fb_fill_rect(r.x, r.y, r.w, r.h, uc_col(UC_C_SIDEBAR_BG));
    fb_vline(r.x + r.w - 1, r.y, r.h, uc_col(UC_C_SIDEBAR_BORDER));
    uc_ui_text(r.x + 10, r.y + 6, view_title(UC.view), uc_col(UC_C_SIDEBAR_TITLE));
    body = (UcRect){ r.x, r.y + th, r.w - 1, r.h - th };
    fb_set_clip(body.x, body.y, body.w, body.h);
    if (UC.view != UC_VIEW_SCM) g_scm_shown = 0;
    switch (UC.view) {
    case UC_VIEW_EXPLORER:   sidebar_explorer(body); break;
    case UC_VIEW_SEARCH:     sidebar_search(body); break;
    case UC_VIEW_SCM:        sidebar_scm(body); break;
    case UC_VIEW_RUN:        sidebar_run(body); break;
    case UC_VIEW_EXTENSIONS: sidebar_ext(body); break;
    case UC_VIEW_ASSIST:     uc_ai_draw(body); break;
    default: break;
    }
    fb_reset_clip();
}

static void explorer_activate(int k)
{
    ExpRow *e;
    if (k < 0 || k >= g_nexp) return;
    e = &g_exp[k];
    if (e->isdir) {
        char full[UC_PATH_MAX];
        uc_path_join(full, sizeof full, e->dir, e->name);
        dir_toggle(full);
        uc_explorer_refresh();
    } else {
        int i = uc_doc_open(UC.ws_vol, e->dir, e->name);
        if (i >= 0) uc_focus(UC_F_EDITOR);
        else uc_notify("Could not open the file", UC_SEV_ERROR);
    }
}

int uc_sidebar_event(UcRect r, const unoui_event *e)
{
    int th = row_h() + 4, rh = row_h();
    if (e->kind == UI_EV_WHEEL) {
        if (UC.view == UC_VIEW_EXPLORER) {
            g_expscroll += e->wheel * 3;
            if (g_expscroll < 0) g_expscroll = 0;
            if (g_expscroll > g_nexp - 1) g_expscroll = g_nexp > 0 ? g_nexp - 1 : 0;
        } else if (UC.view == UC_VIEW_SEARCH) {
            g_hitscroll += e->wheel * 3;
            if (g_hitscroll < 0) g_hitscroll = 0;
        } else if (UC.view == UC_VIEW_SCM) {
            g_scmscroll += e->wheel * 3;
            if (g_scmscroll < 0) g_scmscroll = 0;
            if (g_scmscroll > g_nscmrow - 1) g_scmscroll = g_nscmrow > 0 ? g_nscmrow - 1 : 0;
        } else if (UC.view == UC_VIEW_ASSIST)
            return uc_ai_event(r, e);
        return 1;
    }
    if (e->kind != UI_EV_MOUSE_DOWN) return 0;
    uc_focus(UC_F_SIDEBAR);
    if (UC.view == UC_VIEW_ASSIST) return uc_ai_event(r, e);
    if (UC.view == UC_VIEW_EXPLORER) {
        int k = g_expscroll + (e->y - (r.y + th + rh)) / rh;
        if (e->y < r.y + th + rh) return 1;              /* the folder header */
        if (k >= 0 && k < g_nexp) {
            g_expsel = k;
            explorer_activate(k);
        }
        return 1;
    }
    if (UC.view == UC_VIEW_SEARCH) {
        int y0 = r.y + th + 6 + uc_ui_h() + 8 + 8 + rh;
        int k = g_hitscroll + (e->y - y0) / rh;
        if (k >= 0 && k < g_nrow) {
            g_hitsel = k;
            search_open_row(k);
        }
        return 1;
    }
    if (UC.view == UC_VIEW_EXTENSIONS) {
        int k = (e->y - (r.y + th + 4)) / (rh * 2 + 4);
        if (k >= 0 && k < uc_ext_count()) g_extsel = k;
        return 1;
    }
    if (UC.view == UC_VIEW_SCM) {
        /* The painter inserts a section heading before the first row of each
         * section, so the row a y lands on is counted the same way rather
         * than divided out - two places computing one layout is how a click
         * ends up one row off. */
        int y = r.y + th + 4 + row_h() + 4, i, was = -1;
        scm_rows();
        for (i = g_scmscroll; i < g_nscmrow; i++) {
            if (g_scmrow[i].staged != was) { was = g_scmrow[i].staged; y += rh; }
            if (e->y >= y && e->y < y + rh) {
                g_scmsel = i;
                /* the action column, at the right edge */
                if (e->x >= r.x + r.w - 40) {
                    if (g_scmrow[i].staged) uc_scm_unstage_file(g_scmrow[i].idx);
                    else                    uc_scm_stage_file(g_scmrow[i].idx);
                }
                break;
            }
            y += rh;
        }
        return 1;
    }
    return 1;
}

int uc_sidebar_key(int key, int mods, int ch)
{
    (void)mods;
    if (UC.view == UC_VIEW_ASSIST) return uc_ai_key(key, mods, ch);
    if (UC.view == UC_VIEW_EXPLORER) {
        if (key == UI_KEY_UP)   { if (g_expsel > 0) g_expsel--; return 1; }
        if (key == UI_KEY_DOWN) { if (g_expsel < g_nexp - 1) g_expsel++; return 1; }
        if (key == UI_KEY_ENTER) { explorer_activate(g_expsel); return 1; }
        if (key == UI_KEY_LEFT || key == UI_KEY_RIGHT) { explorer_activate(g_expsel); return 1; }
        return 0;
    }
    if (UC.view == UC_VIEW_SEARCH) {
        /* Escape stops a running search.  It is only a cancel because the scan
         * runs in slices - a synchronous walk would not be here to read it. */
        if (key == UI_KEY_ESC && g_searching) { uc_search_cancel(); return 1; }
        if (key == UI_KEY_TAB) { g_rfield = !g_rfield; return 1; }
        if (key == UI_KEY_BACKSPACE) {
            if (g_rfield) { if (g_rlen > 0) g_repl[--g_rlen] = 0; return 1; }
            if (g_qlen > 0) g_query[--g_qlen] = 0;
            uc_search_run(g_query);
            return 1;
        }
        /* Enter in the REPLACE box applies to the selected row; in the search
         * box it OPENS the selected result.  Enter used to re-run the search,
         * which meant the keyboard could move the selection and never act on
         * it - the mouse was the only way to reach a hit. */
        if (key == UI_KEY_ENTER) {
            if (g_rfield) search_replace_row(g_hitsel);
            else search_open_row(g_hitsel);
            return 1;
        }
        if (key == UI_KEY_UP)   { if (g_hitsel > 0) g_hitsel--; return 1; }
        if (key == UI_KEY_DOWN) { if (g_hitsel < g_nrow - 1) g_hitsel++; return 1; }
        if (ch >= 32 && ch < 127) {
            if (g_rfield) {
                if (g_rlen < (int)sizeof g_repl - 1) {
                    g_repl[g_rlen++] = (char)ch;
                    g_repl[g_rlen] = 0;
                }
                return 1;
            }
            if (g_qlen < (int)sizeof g_query - 1) {
                g_query[g_qlen++] = (char)ch;
                g_query[g_qlen] = 0;
                /* search as you type: each keystroke restarts the sliced scan,
                 * and the previous one is abandoned rather than raced */
                uc_search_run(g_query);
            }
            return 1;
        }
        return 0;
    }
    if (UC.view == UC_VIEW_EXTENSIONS) {
        if (key == UI_KEY_UP)   { if (g_extsel > 0) g_extsel--; return 1; }
        if (key == UI_KEY_DOWN) { if (g_extsel < uc_ext_count() - 1) g_extsel++; return 1; }
        if (key == UI_KEY_ENTER) {
            UcExt *x = uc_ext_at(g_extsel);
            if (x) uc_ext_enable(g_extsel, !x->enabled);
            return 1;
        }
        return 0;
    }
    if (UC.view == UC_VIEW_RUN) {
        if (key == UI_KEY_ENTER) { uc_launch_run(-1); return 1; }
        return 0;
    }
    return 0;
}

/* ---- editor tabs ----------------------------------------------------------------- */
#define TAB_W 132

/* The strip SCROLLS to keep the active tab on screen.  A tab you cannot see
 * is a tab you cannot close, and the editor you are typing into being the one
 * off the right-hand end is worse than either. */
static int g_tabfirst[UC_GROUPS];

/* Each GROUP has its own strip, showing only its own editors (UCD-18), so the
 * index a tab sits at is a position in that group rather than in the global
 * document list. */
static void tabs_reveal(UcRect r, int g)
{
    int n = uc_group_count(g), active = -1, i;
    int fit = r.w / TAB_W;
    for (i = 0; i < n; i++) if (uc_group_doc(g, i) == uc_group_active(g)) active = i;
    if (fit < 1) fit = 1;
    if (active >= 0 && active < g_tabfirst[g]) g_tabfirst[g] = active;
    if (active >= g_tabfirst[g] + fit) g_tabfirst[g] = active - fit + 1;
    if (g_tabfirst[g] > n - fit) g_tabfirst[g] = n - fit;
    if (g_tabfirst[g] < 0) g_tabfirst[g] = 0;
}

void uc_tabs_group_draw(UcRect r, int g)
{
    int i, x = r.x, active = uc_group_active(g), n = uc_group_count(g);
    fb_fill_rect(r.x, r.y, r.w, r.h, uc_col(UC_C_TABS_BG));
    tabs_reveal(r, g);
    for (i = g_tabfirst[g]; i < n; i++) {
        int di = uc_group_doc(g, i);
        UcDoc *d = uc_doc_at(di);
        char t[UC_NAME_MAX];
        int on = (di == active), w = TAB_W;
        if (!d) continue;
        if (x + w > r.x + r.w) break;
        fb_fill_rect(x, r.y, w, r.h,
                     on ? uc_col(UC_C_TAB_ACTIVE_BG) : uc_col(UC_C_TAB_INACTIVE_BG));
        fb_vline(x + w - 1, r.y, r.h, uc_col(UC_C_TAB_BORDER));
        if (on) fb_hline(x, r.y, w - 1, uc_col(UC_C_TAB_ACTIVE_TOP));
        uc_doc_title(d, t, sizeof t);
        fb_set_clip(x + 8, r.y, w - 34, r.h);
        uc_ui_text(x + 10, r.y + (r.h - uc_ui_h()) / 2, t,
                   on ? uc_col(UC_C_TAB_ACTIVE_FG) : uc_col(UC_C_TAB_INACTIVE_FG));
        fb_reset_clip();
        if (d->dirty) {
            fb_round_rect(x + w - 22, r.y + r.h / 2 - 4, 9, 9, 4, uc_col(UC_C_TAB_MODIFIED));
        } else {
            /* the close cross */
            int cx = x + w - 20, cy = r.y + r.h / 2 - 4, k;
            fb_px c = on ? uc_col(UC_C_TAB_ACTIVE_FG) : uc_col(UC_C_TAB_INACTIVE_FG);
            for (k = 0; k < 8; k++) {
                fb_pixel(cx + k, cy + k, c);
                fb_pixel(cx + 7 - k, cy + k, c);
            }
        }
        x += w;
    }
    fb_hline(r.x, r.y + r.h - 1, r.w, uc_col(UC_C_TAB_BORDER));
}

void uc_tabs_draw(UcRect r) { uc_tabs_group_draw(r, 0); }

int uc_tabs_group_event(UcRect r, const unoui_event *e, int g)
{
    int i, x = r.x, n = uc_group_count(g);
    if (e->kind == UI_EV_WHEEL) {
        g_tabfirst[g] += e->wheel;
        if (g_tabfirst[g] < 0) g_tabfirst[g] = 0;
        if (g_tabfirst[g] > n - 1) g_tabfirst[g] = n > 0 ? n - 1 : 0;
        return 1;
    }
    if (e->kind != UI_EV_MOUSE_DOWN) return 0;
    for (i = g_tabfirst[g]; i < n; i++) {
        if (e->x >= x && e->x < x + TAB_W) {
            int di = uc_group_doc(g, i);
            UcDoc *d = uc_doc_at(di);
            if (!d) return 1;
            /* Closing a tab closes it IN THIS GROUP.  The same file open in
             * the other group is a different view of it and stays (UCD-18);
             * the buffer only goes when no group is showing it. */
            if (e->x >= x + TAB_W - 24 && !d->dirty) {
                uc_group_close(g, di);
                if (!uc_group_shows(di)) uc_doc_close(di);
            } else {
                uc_group_focus(g);
                uc_group_show(g, di);
                uc_focus(UC_F_EDITOR);
            }
            return 1;
        }
        x += TAB_W;
    }
    return 1;
}

int uc_tabs_event(UcRect r, const unoui_event *e)
{ return uc_tabs_group_event(r, e, 0); }

void uc_breadcrumb_draw(UcRect r)
{
    UcDoc *d = uc_doc_active();
    char path[UC_FULL_MAX];
    fb_fill_rect(r.x, r.y, r.w, r.h, uc_col(UC_C_EDITOR_BG));
    if (!d) return;
    uc_doc_path(d, path, sizeof path);
    {
        /* the path with its separators spaced out, the way breadcrumbs read */
        char out[110];
        int i = 0, o = 0;
        while (path[i] && o < (int)sizeof out - 4) {
            if (path[i] == '\\') { out[o++] = ' '; out[o++] = '>'; out[o++] = ' '; }
            else out[o++] = path[i];
            i++;
        }
        out[o] = 0;
        fb_set_clip(r.x, r.y, r.w, r.h);
        uc_ui_text(r.x + 12, r.y + (r.h - uc_ui_h()) / 2, out, uc_col(UC_C_BREADCRUMB_FG));
        fb_reset_clip();
    }
}

/* ---- the panel -------------------------------------------------------------------- */
static int g_probsel, g_probscroll, g_outscroll;
/* Where the E/W counts were painted, so a click on them can reach the panel
 * they are about.  Measured rather than assumed: the folder name sits to their
 * left and its width is whatever the workspace is called. */
/* ---- the status bar's items (UCD-37a) -------------------------------------
 * The bar used to be a chain of x-range guesses in its event handler, written
 * from memory of what the drawing code had done - and it had already been
 * wrong once, sending every click on the error count to the Explorer, which
 * the comment there records. The draw now RECORDS what it placed and where,
 * and the keyboard and the mouse both read that. One layout, one truth.
 *
 * Recording every item, not only the clickable ones: an item a screen reader
 * should read is not the same set as an item a click should activate, and
 * UCD-37b needs the larger one. */
#define UC_SI_MAX 12
enum { SI_INFO = 0, SI_FOLDER, SI_BRANCH, SI_PROBLEMS, SI_POSITION, SI_LANGUAGE };
typedef struct { int x, w, act; const char *name; } UcStatusItem;
static UcStatusItem g_sitem[UC_SI_MAX];
static int g_nsitem, g_status_focus;

static void sitem(int x, int w, int act, const char *name)
{
    if (g_nsitem >= UC_SI_MAX || w <= 0) return;
    g_sitem[g_nsitem].x = x;
    g_sitem[g_nsitem].w = w;
    g_sitem[g_nsitem].act = act;
    g_sitem[g_nsitem].name = name;
    g_nsitem++;
}

/* Left to right, which is the order a keyboard should walk them and NOT the
 * order they are drawn in - the right-hand group lays itself out backwards
 * from the right edge (see the comment on uc_status_draw). */
static void sitem_sort(void)
{
    int i, j;
    for (i = 1; i < g_nsitem; i++) {
        UcStatusItem t = g_sitem[i];
        for (j = i; j > 0 && g_sitem[j - 1].x > t.x; j--) g_sitem[j] = g_sitem[j - 1];
        g_sitem[j] = t;
    }
}

static void sitem_activate(int i)
{
    if (i < 0 || i >= g_nsitem) return;
    switch (g_sitem[i].act) {
    case SI_FOLDER:   uc_toggle_sidebar(UC_VIEW_EXPLORER); break;
    case SI_BRANCH:   uc_show_view(UC_VIEW_SCM);           break;
    case SI_PROBLEMS: uc_toggle_panel(UC_PANEL_PROBLEMS);  break;
    case SI_POSITION: uc_quick_open(UC_Q_LINE);            break;
    case SI_LANGUAGE: uc_quick_open(UC_Q_LANG);            break;
    default: break;                       /* informational: nothing to open */
    }
}

static void panel_problems(UcRect r)
{
    int i, rh = row_h(), rows = r.h / rh;
    if (!g_nprob) {
        uc_ui_text(r.x + 12, r.y + 6, "No problems have been detected.",
                   uc_col(UC_C_BREADCRUMB_FG));
        return;
    }
    if (g_probsel < g_probscroll) g_probscroll = g_probsel;
    if (g_probsel >= g_probscroll + rows) g_probscroll = g_probsel - rows + 1;
    for (i = 0; i < rows; i++) {
        int k = g_probscroll + i, y = r.y + i * rh;
        char loc[36], num[16];
        UcProblem *p;
        if (k >= g_nprob) break;
        p = &g_prob[k];
        if (k == g_probsel) fb_fill_rect(r.x, y, r.w, rh, uc_col(UC_C_LIST_SEL_BG));
        fb_fill_rect(r.x + 8, y + rh / 2 - 3, 6, 6,
                     p->sev == UC_SEV_ERROR ? uc_col(UC_C_ERROR_FG) :
                     p->sev == UC_SEV_WARN  ? uc_col(UC_C_WARN_FG)
                                            : uc_col(UC_C_INFO_FG));
        uc_scpy(loc, p->file, sizeof loc);
        uc_scat(loc, ":", sizeof loc);
        uc_itoa(num, p->line);
        uc_scat(loc, num, sizeof loc);
        fb_set_clip(r.x, y, r.w, rh);
        uc_ui_text(r.x + 20, y + 3, loc, uc_col(UC_C_LIST_HIGHLIGHT));
        uc_ui_text(r.x + 24 + uc_ui_text_w(loc), y + 3, p->msg, uc_col(UC_C_PANEL_TITLE));
        fb_reset_clip();
    }
}

static void panel_output(UcRect r)
{
    UcOutChannel *c;
    int i, rh = uc_line_h(), rows = (r.h - rh) / rh, first;
    /* the channel selector */
    for (i = 0; i < g_nout; i++) {
        int x = r.x + 10 + i * 110;
        fb_px col = (i == g_outsel) ? uc_col(UC_C_PANEL_TITLE) : uc_col(UC_C_PANEL_TITLE_DIM);
        uc_ui_text(x, r.y + 2, g_out[i].name, col);
        if (i == g_outsel) fb_hline(x, r.y + uc_ui_h() + 3, uc_ui_text_w(g_out[i].name), col);
    }
    if (!g_nout) {
        uc_ui_text(r.x + 12, r.y + 6, "No output channels yet.", uc_col(UC_C_BREADCRUMB_FG));
        return;
    }
    c = &g_out[g_outsel];
    first = c->n - rows - g_outscroll;
    if (first < 0) first = 0;
    for (i = 0; i < rows && first + i < c->n; i++)
        uc_mono(r.x + 10, r.y + rh + i * rh, c->line[(c->head + first + i) % OUT_LINES],
                uc_col(UC_C_PANEL_TITLE), 0);
}

void uc_panel_draw(UcRect r)
{
    static const char *const tabs[UC_PANEL_N] = { "PROBLEMS", "OUTPUT", "TERMINAL" };
    int i, x = r.x + 12, th = row_h() + 6;
    UcRect body;
    fb_fill_rect(r.x, r.y, r.w, r.h, uc_col(UC_C_PANEL_BG));
    fb_hline(r.x, r.y, r.w, uc_col(UC_C_PANEL_BORDER));
    for (i = 0; i < UC_PANEL_N; i++) {
        int on = UC.panel_tab == i, w;
        char label[32];
        uc_scpy(label, tabs[i], sizeof label);
        if (i == UC_PANEL_PROBLEMS && g_nprob) {
            char num[12];
            uc_itoa(num, g_nprob);
            uc_scat(label, " ", sizeof label);
            uc_scat(label, num, sizeof label);
        }
        w = uc_ui_text_w(label);
        uc_ui_text(x, r.y + 6, label,
                   on ? uc_col(UC_C_PANEL_TITLE) : uc_col(UC_C_PANEL_TITLE_DIM));
        if (on) fb_hline(x, r.y + th - 3, w, uc_col(UC_C_PANEL_TITLE));
        x += w + 22;
    }
    body = (UcRect){ r.x, r.y + th, r.w, r.h - th };
    fb_set_clip(body.x, body.y, body.w, body.h);
    switch (UC.panel_tab) {
    case UC_PANEL_PROBLEMS: panel_problems(body); break;
    case UC_PANEL_OUTPUT:   panel_output(body); break;
    case UC_PANEL_TERMINAL: uc_term_draw(body, UC.focus == UC_F_PANEL); break;
    default: break;
    }
    fb_reset_clip();
}

int uc_panel_event(UcRect r, const unoui_event *e)
{
    int i, x = r.x + 12, th = row_h() + 6;
    if (e->kind == UI_EV_WHEEL) {
        if (UC.panel_tab == UC_PANEL_OUTPUT) {
            g_outscroll += e->wheel * -3;
            if (g_outscroll < 0) g_outscroll = 0;
        } else if (UC.panel_tab == UC_PANEL_PROBLEMS) {
            g_probscroll += e->wheel * 3;
            if (g_probscroll < 0) g_probscroll = 0;
        }
        return 1;
    }
    if (e->kind != UI_EV_MOUSE_DOWN) return 0;
    uc_focus(UC_F_PANEL);
    if (e->y < r.y + th) {
        for (i = 0; i < UC_PANEL_N; i++) {
            int w = uc_ui_text_w(i == 0 ? "PROBLEMS" : i == 1 ? "OUTPUT" : "TERMINAL");
            if (e->x >= x - 6 && e->x < x + w + 10) { UC.panel_tab = i; return 1; }
            x += w + 22;
        }
        return 1;
    }
    if (UC.panel_tab == UC_PANEL_PROBLEMS) {
        int k = g_probscroll + (e->y - (r.y + th)) / row_h();
        if (k >= 0 && k < g_nprob) {
            UcProblem *p = &g_prob[k];
            int di;
            g_probsel = k;
            /* The problem's OWN directory when it has one.  A build prints a
             * leaf and nothing else, so those still open against the workspace
             * directory; a language server addresses files by URI and knows
             * which of two same-named files it meant. */
            di = uc_doc_open(p->vol, p->dir[0] ? p->dir : UC.ws_dir, p->file);
            (void)di;
            /* also a jump, and also worth coming back from (UCD-26) */
            uc_nav_goto(p->vol, p->dir[0] ? p->dir : UC.ws_dir, p->file,
                        p->line - 1, p->col > 0 ? p->col - 1 : 0);
        }
    }
    if (UC.panel_tab == UC_PANEL_OUTPUT && e->y < r.y + th + uc_line_h()) {
        int k = (e->x - r.x - 10) / 110;
        if (k >= 0 && k < g_nout) g_outsel = k;
    }
    return 1;
}

int uc_panel_key(int key, int mods, int ch)
{
    if (UC.panel_tab == UC_PANEL_TERMINAL) return uc_term_key(key, mods, ch);
    if (UC.panel_tab == UC_PANEL_PROBLEMS) {
        if (key == UI_KEY_UP)   { if (g_probsel > 0) g_probsel--; return 1; }
        if (key == UI_KEY_DOWN) { if (g_probsel < g_nprob - 1) g_probsel++; return 1; }
    }
    return 0;
}

/* ---- status bar --------------------------------------------------------------------- */
/* THE RIGHT-HAND ITEMS ARE DRAWN FIRST, and their leftmost edge becomes the
 * clip for everything on the left.  A status bar is the one strip where two
 * independent things lay themselves out towards each other, and drawing the
 * left first means a long transient message writes straight through "Ln 1,
 * Col 1".  Which it did. */
void uc_status_draw(UcRect r)
{
    UcDoc *d = uc_doc_active();
    char buf[80], num[16];
    int x, ty = r.y + (r.h - uc_ui_h()) / 2, right_edge;
    fb_px bg = uc_doc_count() ? uc_col(UC_C_STATUS_BG) : uc_col(UC_C_STATUS_NOFOLDER);
    fb_px fg = uc_col(UC_C_STATUS_FG);
    fb_fill_rect(r.x, r.y, r.w, r.h, bg);
    g_nsitem = 0;

    /* right, in VS Code's order: position, indentation, encoding, EOL, language */
    x = r.x + r.w - 10;
    {
        UcLang *L = d ? uc_lang_at(d->lang) : 0;
        const char *lang = L ? L->name : "Plain Text";
        x -= uc_ui_text_w(lang);
        uc_ui_text(x, ty, lang, fg);
        sitem(x, uc_ui_text_w(lang), SI_LANGUAGE, "Language Mode");
        x -= 16;
    }
    {
        /* THIS FILE's endings, which is what the status bar is for - showing
         * the global setting there told you what you had configured, not what
         * you had open (UCD-20) */
        int crlf = uc_cfg_is_user("files.eol")
                     ? !strcmp(uc_cfg_str("files.eol"), "crlf")
                     : (d && d->eol_crlf);
        const char *eol = crlf ? "CRLF" : "LF";
        x -= uc_ui_text_w(eol);
        uc_ui_text(x, ty, eol, fg);
        sitem(x, uc_ui_text_w(eol), SI_INFO, "End of Line");
        x -= 16;
    }
    x -= uc_ui_text_w("UTF-8");
    uc_ui_text(x, ty, "UTF-8", fg);
    sitem(x, uc_ui_text_w("UTF-8"), SI_INFO, "Encoding");
    x -= 16;
    if (d) {
        uc_scpy(buf, uc_doc_spaces(d) ? "Spaces: " : "Tab Size: ", sizeof buf);
        uc_itoa(num, uc_doc_tabsize(d));
        uc_scat(buf, num, sizeof buf);
        x -= uc_ui_text_w(buf);
        uc_ui_text(x, ty, buf, fg);
        sitem(x, uc_ui_text_w(buf), SI_INFO, "Indentation");
        x -= 16;
        uc_scpy(buf, "Ln ", sizeof buf);
        uc_itoa(num, uc_line_of(d, d->cur[d->ncur-1].caret) + 1);
        uc_scat(buf, num, sizeof buf);
        uc_scat(buf, ", Col ", sizeof buf);
        uc_itoa(num, uc_col_of(d, d->cur[d->ncur-1].caret) + 1);
        uc_scat(buf, num, sizeof buf);
        if (d->ncur > 1) {
            uc_itoa(num, d->ncur);
            uc_scat(buf, "  (", sizeof buf);
            uc_scat(buf, num, sizeof buf);
            uc_scat(buf, " sel)", sizeof buf);
        }
        x -= uc_ui_text_w(buf);
        uc_ui_text(x, ty, buf, fg);
        sitem(x, uc_ui_text_w(buf), SI_POSITION, "Cursor Position");
    }
    right_edge = x - 10;

    /* left: the folder, the problem counts, then whatever room is left */
    x = r.x + 8;
    uc_scpy(buf, uno_fs_volume_name(UC.ws_vol), sizeof buf);
    if (UC.ws_dir[0]) { uc_scat(buf, "\\", sizeof buf); uc_scat(buf, UC.ws_dir, sizeof buf); }
    fb_set_clip(r.x, r.y, right_edge > r.x ? right_edge - r.x : 0, r.h);
    uc_ui_text(x, ty, buf, fg);
    sitem(x, uc_ui_text_w(buf), SI_FOLDER, "Workspace Folder");
    x += uc_ui_text_w(buf) + 16;

    /* The branch (UCD-31), left of the problem counts and right of the folder,
     * which is where VS Code puts it - and only when there IS one, since a
     * blank slot where a branch goes reads as "no branch" rather than as "not
     * a repository". */
    if (uc_scm_repo() && uc_scm_branch_name()[0]) {
        uc_scpy(buf, uc_scm_branch_name(), sizeof buf);
        uc_ui_text(x, ty, buf, fg);
        sitem(x, uc_ui_text_w(buf), SI_BRANCH, "Source Control Branch");
        x += uc_ui_text_w(buf) + 16;
    }

    /* The counts carry their SEVERITY's colour once they are non-zero (UCD-23).
     * A red 3 is read without being looked at; a "E 3" in the status bar's own
     * grey has to be read, and the whole point of putting it there is that
     * nobody reads the status bar.  At zero they stay grey - a green light
     * nobody asked for is noise. */
    {
        int ne = uc_problems_count(UC_SEV_ERROR);
        int nw = uc_problems_count(UC_SEV_WARN);
        int ew_x = x;
        uc_itoa(num, ne);
        uc_scpy(buf, "E ", sizeof buf);
        uc_scat(buf, num, sizeof buf);
        uc_ui_text(x, ty, buf, ne ? uc_col(UC_C_ERROR_FG) : fg);
        x += uc_ui_text_w(buf) + 10;

        uc_itoa(num, nw);
        uc_scpy(buf, "W ", sizeof buf);
        uc_scat(buf, num, sizeof buf);
        uc_ui_text(x, ty, buf, nw ? uc_col(UC_C_WARN_FG) : fg);
        x += uc_ui_text_w(buf) + 16;
        sitem(ew_x, x - 16 - ew_x, SI_PROBLEMS, "Problems");
    }

    if (uc_status_msg_get()[0]) uc_ui_text(x, ty, uc_status_msg_get(), fg);
    fb_reset_clip();

    sitem_sort();
    if (g_status_focus >= g_nsitem) g_status_focus = g_nsitem ? g_nsitem - 1 : 0;
    /* The ring goes on LAST and outside the clip, or the left-hand clip that
     * keeps a long message off "Ln 1, Col 1" would also cut the ring in half
     * for every item to the right of it. */
    if (UC.focus == UC_F_STATUS && g_nsitem) {
        UcStatusItem *s = &g_sitem[g_status_focus];
        focus_ring(s->x - 3, r.y + 1, s->w + 6, r.h - 2, bg);
    }
}

/* Left/Right walk the items, Enter activates one, Escape returns to the
 * editor. Items that are purely informational are still walked - a screen
 * reader user is entitled to hear the encoding, and skipping them would make
 * the keyboard order disagree with what is on screen. */
int uc_status_key(int key, int mods)
{
    (void)mods;
    if (!g_nsitem) return 0;
    switch (key) {
    case UI_KEY_LEFT:
        g_status_focus = g_status_focus > 0 ? g_status_focus - 1 : g_nsitem - 1;
        return 1;
    case UI_KEY_RIGHT:
        g_status_focus = g_status_focus < g_nsitem - 1 ? g_status_focus + 1 : 0;
        return 1;
    case UI_KEY_HOME: g_status_focus = 0;             return 1;
    case UI_KEY_END:  g_status_focus = g_nsitem - 1;  return 1;
    case UI_KEY_ESC:  uc_focus(UC_F_EDITOR);          return 1;
    case UI_KEY_ENTER:
    case ' ':
        sitem_activate(g_status_focus);
        return 1;
    default: break;
    }
    return 0;
}

/* The name of whatever the status bar has focused, for UCD-37b. "" when the
 * bar is not focused, so a caller cannot announce a selection that is not
 * being shown. */
const char *uc_status_focus_name(void)
{
    if (UC.focus != UC_F_STATUS || !g_nsitem) return "";
    return g_sitem[g_status_focus].name;
}

int uc_status_event(UcRect r, const unoui_event *e)
{
    int i;
    (void)r;
    if (e->kind != UI_EV_MOUSE_DOWN) return 0;
    /* Against the recorded rectangles rather than against remembered x-ranges.
     * The chain this replaces had to test the problem counts BEFORE the folder
     * band because the two overlapped, and getting that order wrong - which it
     * once was - sent every click on "E 3" to the Explorer. Real rectangles do
     * not overlap, so there is no order to get wrong. */
    for (i = 0; i < g_nsitem; i++) {
        if (e->x < g_sitem[i].x || e->x >= g_sitem[i].x + g_sitem[i].w) continue;
        uc_focus(UC_F_STATUS);        /* a click focuses what it hit */
        g_status_focus = i;
        sitem_activate(i);
        return 1;
    }
    /* Bare bar: focus it and leave the selection where it was, so a click on
     * the empty stretch is a way IN rather than a way to lose your place. */
    uc_focus(UC_F_STATUS);
    return 1;
}

void uc_view_init(void)
{
    g_nprob = 0;
    g_nout = 0;
    g_nnotif = 0;
    g_nexp = 0;
    g_nopen = 0;
    uc_output_channel("Log");
    uc_explorer_refresh();
}

/* Field readers for the headless driver, which may not include unocode.h and
 * so cannot reach into a UcProblem (UCD-23).  Same opaque-handle convention as
 * uc_doc_active(): the pointer came from uc_problem_at() and goes straight
 * back. */
int uc_problem_line(UcProblem *p)   { return p ? p->line : 0; }
int uc_problem_col(UcProblem *p)    { return p ? p->col : 0; }
int uc_problem_endcol(UcProblem *p) { return p ? p->end_col : 0; }
int uc_problem_sev(UcProblem *p)    { return p ? (int)p->sev : -1; }
const char *uc_problem_msg(UcProblem *p)  { return p ? p->msg : ""; }
const char *uc_problem_file(UcProblem *p) { return p ? p->file : ""; }
