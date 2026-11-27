/* uno_rx.h - the system's regular-expression engine (unorx).
 *
 * One engine for the whole OS: UnoCode's grammars and Find, Mammoth's search,
 * and whatever comes next (a RegExp for unojs) all call this. The engine is
 * UnoCode's uc_rx.c, canonical in hmofet/unocode-desktop and vendored at
 * pc64/unocode/uc_rx.c; the kernel compiles that file once and exports it
 * (README.md here says why it is not a copy).
 *
 * Byte-oriented: patterns and subjects are bytes (UTF-8 passes through as
 * bytes, so `.` matches one BYTE and case folding is ASCII only). Supported
 * syntax: pc64/unocode/uc_rx.h.
 */
#ifndef UNO_RX_H
#define UNO_RX_H

#define UNO_RX_CAPS   10          /* groups 0..9: caps[] holds 2 * this ints   */
#define UNO_RX_GAVEUP (-1)        /* uno_rx_exec: undecided, not "no match"    */

#ifdef __cplusplus
extern "C" {
#endif

typedef struct UcRx uno_rx;

/* 0 on a bad pattern, the reason in err[errcap] */
uno_rx *uno_rx_compile(const char *pat, int icase, char *err, int errcap);
void    uno_rx_free(uno_rx *rx);
/* Leftmost match in s[from..len). 1 = found (caps[2g], caps[2g+1] = group g's
 * byte range, -1 for a group that did not take part), 0 = no match,
 * UNO_RX_GAVEUP = the step budget ran out first: a search tool must say so
 * rather than report "not found". `bol`: index `from` is a line start. */
int     uno_rx_exec(uno_rx *rx, const char *s, int len, int from, int bol, int *caps);
int     uno_rx_ngroups(const uno_rx *rx);

#ifdef __cplusplus
}
#endif
#endif /* UNO_RX_H */
