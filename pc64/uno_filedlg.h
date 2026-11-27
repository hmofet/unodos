/* uno_filedlg.h - shell services every document app needs (pc64).
 *
 * THE FILE DIALOGS. Modal: they return when the person decides, and while one
 * is up the caller's frame hook and every task pause. `path` is in and out,
 * "N:\folder\file" with N the uno_fs volume; on the way in it says where to
 * start (and, for Save, the suggested name; "" = the preferred volume's root).
 * 1 = chosen (path filled), 0 = cancelled. Open only returns a file that
 * exists; Save may return a new name, which needs to be 8.3 on FAT until
 * long-name writing lands (the dialog does not police that; the open does).
 *
 * THE CLIPBOARD. One system clipboard of UTF-8 text, any length up to 16 MB,
 * shared by every app and by the scripting surface (usc_ui_clipboard_*).
 * uno_clip_set copies `n` bytes (n < 0: up to the NUL) and returns 1.
 * uno_clip_get copies up to cap-1 bytes and a NUL and returns the FULL length,
 * so a caller can size a buffer by asking with cap 0 first.
 *
 * Added 2026-11-27 (docs/MAMMOTH-PORT-PLAN.md 4.11). */
#ifndef UNO_FILEDLG_H
#define UNO_FILEDLG_H

#ifdef __cplusplus
extern "C" {
#endif

int  uno_ui_file_open(char *path, int cap);
int  uno_ui_file_save(char *path, int cap);

int  uno_clip_set(const char *text, long n);
long uno_clip_get(char *buf, long cap);

#ifdef __cplusplus
}
#endif
#endif /* UNO_FILEDLG_H */
