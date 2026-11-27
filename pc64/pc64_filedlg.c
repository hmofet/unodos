/* ===========================================================================
 * pc64_filedlg.c - the shared Open and Save As dialogs (uno_filedlg.h).
 *
 * Every document app on pc64 had built its own picker (the Office suite's
 * uof_*, UnoCode's quick-open, Studio's file list). This is one dialog any
 * module can call: a volume list, the folder's entries with their LONG names
 * (uno_fs_opendir), Up, a name field, OK and Cancel. Added 2026-11-27 for the
 * Mammoth port (docs/MAMMOTH-PORT-PLAN.md 4.11).
 *
 * MODAL, like the account sheets (pc64_accounts.c): it pumps its own frames
 * with a private unoui_ui until the person decides, then returns. So the
 * caller's frame hook and every task pause while it is up, which is what a
 * caller of a blocking "ask for a file" wants anyway. Unlike the account
 * sheets it does NOT lock out synthetic input: a remote harness drives it like
 * any other window.
 *
 * Paths in and out are "N:\folder\file", N the uno_fs volume.
 * ======================================================================== */
#include "uno_filedlg.h"
#include "unoui.h"
#include "unoui_theme.h"
#include "unoui_anim.h"
#include "fb.h"
#include "pc64_fs.h"
#include "unoauto_remote.h"
#include "uno_debug.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

void uno_pc64_poll(void);
void uno_pc64_mouse(int *x, int *y, int *b);
int  uno_pc64_next_key(int *scan, int *uni, int *ctrl);
void uno_pc64_present(void);
void uno_pc64_delay_ms(int ms);
const struct unoui_theme *pc64_shell_theme(void);
unoui_anim *uno_pc64_anim(void);
unsigned long long uno_time_us(void);

enum { FD_OK = 1, FD_CANCEL, FD_UP, FD_LIST, FD_VOL };

#define FD_MAX   400                       /* entries shown in one folder     */
#define FD_NAME  256

static unoui_ui   DU;
static int        d_lx, d_ly, d_lb;

static char       d_dir[512];               /* "\folder\sub" on d_vol, "" = root */
static int        d_vol;
static char     (*d_names)[FD_NAME];        /* entry names (folders end in '\') */
static const char *d_items[FD_MAX + 1];
static unsigned char d_isdir[FD_MAX + 1];
static int        d_n, d_sel;
static char       d_field[FD_NAME];
static unoui_text d_field_t;
static char       d_where[600], d_msg[160];
static const char *d_vols[16];
static char       d_volnames[16][24];
static int        d_nvol;
static unoui_widget *d_list_w, *d_field_w;

static void fd_frame_input(unoui_action *out, int *got)
{
    unoui_event ev;
    unoui_action a;
    int mx, my, mb, scan, uni, ctrl;
    uno_pc64_poll();
    uno_pc64_mouse(&mx, &my, &mb); mb &= 1;
    if (mx != d_lx || my != d_ly) {
        memset(&ev, 0, sizeof ev); ev.kind = UI_EV_MOUSE_MOVE; ev.x = mx; ev.y = my;
        unoui_handle(&DU, &ev); d_lx = mx; d_ly = my;
    }
    if (mb != d_lb) {
        memset(&ev, 0, sizeof ev); ev.kind = mb ? UI_EV_MOUSE_DOWN : UI_EV_MOUSE_UP;
        ev.x = mx; ev.y = my;
        a = unoui_handle(&DU, &ev);
        if (a.changed && !*got) { *out = a; *got = 1; }
    }
    d_lb = mb;
    while (uno_pc64_next_key(&scan, &uni, &ctrl)) {
        int vk = 0;
        switch (scan) {
        case 0x01: vk = UI_KEY_UP; break;    case 0x02: vk = UI_KEY_DOWN; break;
        case 0x03: vk = UI_KEY_RIGHT; break; case 0x04: vk = UI_KEY_LEFT; break;
        case 0x05: vk = UI_KEY_HOME; break;  case 0x06: vk = UI_KEY_END; break;
        case 0x08: vk = UI_KEY_DELETE; break;case 0x17: vk = UI_KEY_ESC; break;
        }
        if (!vk) {
            if (uni == 0x0D || uni == 0x0A) vk = UI_KEY_ENTER;
            else if (uni == 0x08) vk = UI_KEY_BACKSPACE;
            else if (uni == 0x09) vk = UI_KEY_TAB;
        }
        if (vk == UI_KEY_ENTER) { if (!*got) { out->changed = 1; out->id = FD_OK; *got = 1; } continue; }
        if (vk == UI_KEY_ESC)   { if (!*got) { out->changed = 1; out->id = FD_CANCEL; *got = 1; } continue; }
        memset(&ev, 0, sizeof ev);
        if (vk) { ev.kind = UI_EV_KEY; ev.key = vk; ev.mods = ctrl ? UI_MOD_CTRL : 0; }
        else if (uni >= 32 && uni < 127) { ev.kind = UI_EV_CHAR; ev.ch = uni; }
        else continue;
        a = unoui_handle(&DU, &ev);
        if (a.changed && !*got) { *out = a; *got = 1; }
    }
}

/* one frame: input, a repaint, the duties of the shell's own loop */
static void fd_frame(unoui_action *out, int *got)
{
    unoui_event ev;
    fd_frame_input(out, got);
    memset(&ev, 0, sizeof ev); ev.kind = UI_EV_TICK; unoui_handle(&DU, &ev);
    unoui_anim_frame(uno_pc64_anim());
    unoui_render_ui(&DU);
    uno_pc64_present();
    uno_dbg_heartbeat();
    unoauto_remote_tick();
    if (!*got) uno_pc64_delay_ms(10);
}

static int cmp_entry(const void *a, const void *b)
{
    const char *x = (const char *)a, *y = (const char *)b;
    int dx = x[strlen(x) - 1] == '\\', dy = y[strlen(y) - 1] == '\\';
    if (dx != dy) return dy - dx;                   /* folders first */
    for (; *x && *y; x++, y++) {
        int cx = (*x >= 'A' && *x <= 'Z') ? *x + 32 : *x;
        int cy = (*y >= 'A' && *y <= 'Z') ? *y + 32 : *y;
        if (cx != cy) return cx - cy;
    }
    return (unsigned char)*x - (unsigned char)*y;
}

static void fd_scan(void)
{
    uno_dir *d = uno_fs_opendir(d_vol, d_dir[0] ? d_dir : "");
    uno_dirent e;
    int i;
    d_n = 0;
    while (d && d_n < FD_MAX && uno_fs_readdir(d, &e)) {
        size_t l = strlen(e.name);
        if (l + 2 > FD_NAME || !l) continue;
        memcpy(d_names[d_n], e.name, l + 1);
        if (e.is_dir) { d_names[d_n][l] = '\\'; d_names[d_n][l + 1] = 0; }
        d_n++;
    }
    if (d) uno_fs_closedir(d);
    qsort(d_names, (size_t)d_n, FD_NAME, cmp_entry);
    for (i = 0; i < d_n; i++) {
        d_items[i] = d_names[i];
        d_isdir[i] = d_names[i][strlen(d_names[i]) - 1] == '\\';
    }
    d_sel = d_n ? 0 : -1;
    snprintf(d_where, sizeof d_where, "%d: %s", d_vol, d_dir[0] ? d_dir : "\\");
}

static void fd_refresh_widgets(void)
{
    if (d_list_w) {
        d_list_w->items = d_items; d_list_w->nitems = d_n;
        unoui_list_set_sel(d_list_w, d_sel < 0 ? 0 : d_sel);
    }
}

static void fd_enter(const char *name)            /* a folder: go into it */
{
    size_t l = strlen(d_dir), n = strlen(name);
    if (n && name[n - 1] == '\\') n--;
    if (l + 1 + n + 1 >= sizeof d_dir) return;
    d_dir[l] = '\\';
    memcpy(d_dir + l + 1, name, n);
    d_dir[l + 1 + n] = 0;
    fd_scan(); fd_refresh_widgets();
}

static void fd_up(void)
{
    char *p = strrchr(d_dir, '\\');
    if (!p) return;
    *p = 0;
    fd_scan(); fd_refresh_widgets();
}

/* split "N:\dir\name" into the dialog's starting state */
static void fd_start(const char *path, int save)
{
    int v = 0, i = 0;
    const char *rest, *slash;
    d_dir[0] = 0; d_field[0] = 0;
    d_vol = uno_fs_pref_vol();
    if (path && path[0] >= '0' && path[0] <= '9') {
        while (path[i] >= '0' && path[i] <= '9') v = v * 10 + (path[i++] - '0');
        if (path[i] == ':' && v < uno_fs_volumes()) {
            d_vol = v;
            rest = path + i + 1;
            slash = strrchr(rest, '\\');
            if (slash) {
                size_t dl = (size_t)(slash - rest);
                if (dl < sizeof d_dir) { memcpy(d_dir, rest, dl); d_dir[dl] = 0; }
                if (d_dir[0] && d_dir[0] != '\\') { memmove(d_dir + 1, d_dir, strlen(d_dir) + 1); d_dir[0] = '\\'; }
                if (save) snprintf(d_field, sizeof d_field, "%s", slash + 1);
            } else if (save) snprintf(d_field, sizeof d_field, "%s", rest);
            if (d_dir[0] && !uno_fs_isdir(d_vol, d_dir + 1)) d_dir[0] = 0;
        }
    }
}

static int fd_run(int save, char *path, int cap)
{
    static unoui_window win;
    int W = 480, H = 360, x, y, i, pad = 10, bh = 26, chosen = 0;
    unsigned long long last_click = 0; int last_sel = -1;
    unoui_widget *w;
    if (!path || cap < 8) return 0;
    if (!d_names) d_names = (char (*)[FD_NAME])malloc((size_t)FD_MAX * FD_NAME);
    if (!d_names) return 0;
    fd_start(path, save);
    d_nvol = uno_fs_volumes(); if (d_nvol > 16) d_nvol = 16;
    for (i = 0; i < d_nvol; i++) {
        snprintf(d_volnames[i], sizeof d_volnames[i], "%d: %s", i, uno_fs_volume_name(i));
        d_vols[i] = d_volnames[i];
    }
    fd_scan();
    d_msg[0] = 0;
    if (W > FB_W - 20) W = FB_W - 20;
    if (H > FB_H - 40) H = FB_H - 40;
    x = (FB_W - W) / 2; y = (FB_H - H) / 3;
    memset(&d_field_t, 0, sizeof d_field_t);
    unoui_text_init(&d_field_t, d_field, sizeof d_field, 0);
    d_field_t.len = (int)strlen(d_field); d_field_t.caret = d_field_t.sel = d_field_t.len;

    unoui_window_init(&win, save ? "Save As" : "Open", x, y, W, H);
    w = unoui_add_dropdown(&win, pad, pad, 180, d_vols, d_nvol, d_vol); w->id = FD_VOL;
    w = unoui_add_button(&win, pad + 190, pad, 60, "Up", 0); w->id = FD_UP;
    unoui_add_label(&win, pad + 260, pad + 5, d_where);
    d_list_w = unoui_add_list(&win, pad, pad + bh + 8, W - 2 * pad - 12, H - 3 * bh - 70,
                              d_items, d_n, d_sel < 0 ? 0 : d_sel);
    d_list_w->id = FD_LIST;
    unoui_add_label(&win, pad, H - 2 * bh - 34, "Name:");
    d_field_w = unoui_add_edit(&win, pad + 56, H - 2 * bh - 38, W - 2 * pad - 68, &d_field_t);
    d_field_w->flags |= UI_F_FOCUS;        /* type a name, Enter: no pointer needed */
    unoui_add_label(&win, pad, H - bh - 30, d_msg);
    w = unoui_add_button(&win, W - 2 * pad - 12 - 180, H - bh - 34, 84, save ? "Save" : "Open", UI_F_DEFAULT); w->id = FD_OK;
    w = unoui_add_button(&win, W - 2 * pad - 12 - 88, H - bh - 34, 84, "Cancel", 0); w->id = FD_CANCEL;

    unoui_ui_init(&DU, pc64_shell_theme(), FB_W, FB_H);
    DU.anim = uno_pc64_anim();
    unoui_ui_add(&DU, &win);
    /* unoui_ui_add focuses the window but no widget: the Name field takes the
     * keyboard, so a name can be typed and Entered with no pointer at all */
    DU.focus_wi = (int)(d_field_w - win.w);
    uno_pc64_mouse(&d_lx, &d_ly, &d_lb); d_lb &= 1;

    for (;;) {
        unoui_action a;
        int got = 0;
        memset(&a, 0, sizeof a);
        fd_frame(&a, &got);
        if (!got || !a.changed) continue;
        if (a.kind == UI_ACT_CLOSE || a.id == FD_CANCEL) { chosen = 0; break; }
        if (a.id == FD_VOL) { d_vol = a.value; d_dir[0] = 0; fd_scan(); fd_refresh_widgets(); continue; }
        if (a.id == FD_UP)  { fd_up(); continue; }
        if (a.id == FD_LIST) {
            unsigned long long now = uno_time_us();
            int sel = a.value;
            int twice = sel == last_sel && now - last_click < 450000ull;
            last_sel = sel; last_click = now;
            if (sel < 0 || sel >= d_n) continue;
            d_sel = sel;
            if (!d_isdir[sel]) { unoui_text_set(&d_field_t, d_names[sel]); }
            if (twice) {
                if (d_isdir[sel]) { fd_enter(d_names[sel]); last_sel = -1; }
                else { a.id = FD_OK; }
            }
            if (a.id != FD_OK) continue;
        }
        if (a.id == FD_OK) {
            const char *name = d_field;
            if (!name[0]) {                         /* nothing typed: the selection */
                if (d_sel >= 0 && d_sel < d_n && d_isdir[d_sel]) { fd_enter(d_names[d_sel]); continue; }
                if (d_sel >= 0 && d_sel < d_n) name = d_names[d_sel];
                else continue;
            }
            if (strchr(name, '\\') || strchr(name, '/')) { snprintf(d_msg, sizeof d_msg, "A name, not a path."); continue; }
            {   char rel[600];
                snprintf(rel, sizeof rel, "%s\\%s", d_dir, name);
                if (uno_fs_isdir(d_vol, rel + 1)) { fd_enter(name); unoui_text_set(&d_field_t, ""); continue; }
                if (!save) {
                    uno_file *f = uno_fs_open(d_vol, rel, UNO_O_READ);
                    if (!f) { snprintf(d_msg, sizeof d_msg, "There is no file called %.80s here.", name); continue; }
                    uno_fs_close(f);
                } else if (!uno_fs_writable(d_vol)) {
                    snprintf(d_msg, sizeof d_msg, "This volume cannot be written."); continue;
                }
                if ((int)(strlen(rel) + 8) > cap) { snprintf(d_msg, sizeof d_msg, "That path is too long."); continue; }
                snprintf(path, (size_t)cap, "%d:%s", d_vol, rel);
                chosen = 1;
                break;
            }
        }
    }
    d_list_w = d_field_w = 0;
    return chosen;
}

int uno_ui_file_open(char *path, int cap) { return fd_run(0, path, cap); }
int uno_ui_file_save(char *path, int cap) { return fd_run(1, path, cap); }
