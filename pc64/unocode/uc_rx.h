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
 * uc_rx.h - UnoCode's regular-expression engine, standalone.
 *
 * Self-contained on purpose: no UnoCode types, nothing from the toolkit, only
 * the C library (malloc, memcpy, strncmp). That is what lets a system carry the
 * engine on its own; UnoDOS exports it from the kernel as `unorx`, so the
 * editor, Mammoth and anything else that wants regular expressions share one
 * engine. uc_rx.c includes only this header.
 *
 * Byte-oriented, ASCII case folding. Supported: literals, `.`, classes with
 * ranges, negation, class escapes and POSIX names, \w \W \d \D \s \S
 * \b \B \A \z \G, ^ $, * + ? {n} {n,} {n,m} greedy and lazy, |, (...),
 * (?:...), (?<name>...), (?i) and (?i:...), backreferences \1-\9, and
 * lookahead and lookbehind, positive and negative.
 *
 * A match is bounded: a step budget stops a pattern that backtracks
 * catastrophically. uc_rx_exec reports that as no match, which is right for a
 * grammar (a rule that cannot decide does not colour). A search tool needs to
 * know the difference, so uc_rx_exec_ex reports it separately.
 * ======================================================================== */
#ifndef UC_RX_H
#define UC_RX_H

#define UC_RX_CAPS 10

typedef struct UcRx UcRx;

/* 0 on a bad pattern, with the reason in err[errcap] */
UcRx *uc_rx_compile(const char *pat, int icase, char *err, int errcap);
void  uc_rx_free(UcRx *rx);
/* Search s[from..len) for the leftmost match.  Returns 1 and fills
 * caps[0..2*UC_RX_CAPS) with start/end pairs (group 0 = the whole match, -1 =
 * a group that did not participate), or 0 for no match.  `bol` says whether
 * index `from` is a line start, so `^` behaves.  The step budget running out
 * counts as no match here. */
int   uc_rx_exec(UcRx *rx, const char *s, int len, int from, int bol, int *caps);
/* The same search, with three outcomes: 1 = a match, 0 = no match,
 * UC_RX_GAVEUP = the step budget ran out before the search could decide. */
#define UC_RX_GAVEUP (-1)
int   uc_rx_exec_ex(UcRx *rx, const char *s, int len, int from, int bol, int *caps);
int   uc_rx_ngroups(const UcRx *rx);
/* 1 when the pattern contains \G, whose meaning depends on where the search
 * was told to start - so a cache of "where does this match" keyed on the
 * pattern alone is wrong for it. */
int   uc_rx_ganchored(const UcRx *rx);

#endif /* UC_RX_H */
