/* uno_rx.c - unorx, the kernel face of the regex engine (uno_rx.h).
 *
 * The engine itself is pc64/unocode/uc_rx.c, compiled into the kernel by
 * build.sh. This file only gives it the system's names. UnoCode's module
 * imports the engine's own names (uc_rx_*) from the kernel instead of carrying
 * a copy, which is what makes it ONE engine: a fix lands once. */
#include "uno_rx.h"
#include "uc_rx.h"

uno_rx *uno_rx_compile(const char *pat, int icase, char *err, int errcap)
{ return uc_rx_compile(pat, icase, err, errcap); }
void uno_rx_free(uno_rx *rx) { uc_rx_free(rx); }
int  uno_rx_exec(uno_rx *rx, const char *s, int len, int from, int bol, int *caps)
{ return uc_rx_exec_ex(rx, s, len, from, bol, caps); }
int  uno_rx_ngroups(const uno_rx *rx) { return uc_rx_ngroups(rx); }
