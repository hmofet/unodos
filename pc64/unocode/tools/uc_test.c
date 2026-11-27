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
 * uc_test.c - host tests for UnoCode's two pure-logic foundations.
 *
 * uc_json.c and uc_rx.c have no framebuffer, no toolkit and no filesystem in
 * them, so they can be compiled and exercised on the build host.  That matters
 * more here than usual: EVERY config file, theme, keymap, extension manifest
 * and syntax grammar in UnoCode arrives through these two files, so a bug in
 * either shows up as "themes stopped loading" three layers away from the cause.
 *
 *   cd pc64/unocode && sh tools/test.sh
 * ======================================================================== */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "unocode.h"
#include "uc_diff.h"

static int fails, checks;

static void ck(int cond, const char *what)
{
    checks++;
    if (!cond) { fails++; printf("  FAIL  %s\n", what); }
}

/* ---- JSON ---------------------------------------------------------------- */
static const char *kSettings =
    "// UnoCode settings\n"
    "{\n"
    "    \"editor.fontSize\": 14,\n"
    "    \"editor.tabSize\": 4,\n"
    "    \"editor.insertSpaces\": true,\n"
    "    /* block comment\n"
    "       spanning lines */\n"
    "    \"workbench.colorTheme\": \"Dark+ (default dark)\",\n"
    "    \"editor\": { \"minimap\": { \"enabled\": false } },\n"
    "    \"files.exclude\": [\"*.UNO\", \"*.O\",],\n"
    "    \"escapes\": \"a\\tb\\n\\\"q\\\"\\u00e9\",\n"
    "}\n";

static void test_json(void)
{
    char err[80];
    UcJson *r = uc_json_parse(kSettings, -1, err, sizeof err), *m;
    printf("json:\n");
    ck(r != 0, "settings parse");
    if (!r) { printf("  err: %s\n", err); return; }
    ck(r->type == UJ_OBJ, "root is an object");
    ck((int)uc_json_num(r, "editor.fontSize", 0) == 14, "flat dotted number");
    ck(uc_json_bool(r, "editor.insertSpaces", 0) == 1, "flat dotted bool");
    ck(!strcmp(uc_json_str(r, "workbench.colorTheme", ""), "Dark+ (default dark)"),
       "string value");
    m = uc_json_path(r, "editor.minimap.enabled");
    ck(m && m->type == UJ_BOOL && m->bval == 0, "nested dotted path");
    m = uc_json_member(r, "files.exclude");
    ck(m && m->type == UJ_ARR && m->n == 2, "trailing comma in an array");
    ck(m && uc_json_at(m, 1) && !strcmp(uc_json_at(m, 1)->str, "*.O"), "array index");
    m = uc_json_member(r, "escapes");
    ck(m && m->str && m->str[1] == '\t' && m->str[3] == '\n' && m->str[4] == '"',
       "string escapes");
    ck(m && (unsigned char)m->str[7] == 0xC3 && (unsigned char)m->str[8] == 0xA9,
       "\\u00e9 becomes two UTF-8 bytes");
    uc_json_free(r);

    r = uc_json_parse("{ \"a\": 1, ", -1, err, sizeof err);
    ck(r == 0 && err[0], "unterminated object is an error, with a message");

    r = uc_json_parse("[1, 2.5, -3e2, true, null]", -1, err, sizeof err);
    ck(r && r->n == 5, "array of scalars");
    if (r) {
        ck(uc_json_at(r, 1)->num == 2.5, "fraction");
        ck(uc_json_at(r, 2)->num == -300.0, "exponent");
        uc_json_free(r);
    }
}

/* ---- regex --------------------------------------------------------------- */
static void rx_case(const char *pat, const char *sub, int expect,
                    const char *want)
{
    char err[80];
    int caps[UC_RX_CAPS * 2];
    UcRx *rx = uc_rx_compile(pat, 0, err, sizeof err);
    char label[160];
    int hit;
    snprintf(label, sizeof label, "/%s/ on \"%s\"", pat, sub);
    if (!rx) { checks++; fails++; printf("  FAIL  %s -> compile: %s\n", label, err); return; }
    hit = uc_rx_exec(rx, sub, (int)strlen(sub), 0, 1, caps);
    checks++;
    if (hit != expect) {
        fails++;
        printf("  FAIL  %s -> %s, wanted %s\n", label, hit ? "match" : "no match",
               expect ? "match" : "no match");
    } else if (hit && want) {
        int n = caps[1] - caps[0];
        checks++;
        if (n != (int)strlen(want) || strncmp(sub + caps[0], want, (size_t)n)) {
            fails++;
            printf("  FAIL  %s -> matched \"%.*s\", wanted \"%s\"\n",
                   label, n, sub + caps[0], want);
        }
    }
    uc_rx_free(rx);
}

static void rx_group(const char *pat, const char *sub, int grp, const char *want)
{
    char err[80];
    int caps[UC_RX_CAPS * 2];
    UcRx *rx = uc_rx_compile(pat, 0, err, sizeof err);
    checks++;
    if (!rx) { fails++; printf("  FAIL  /%s/ compile: %s\n", pat, err); return; }
    if (!uc_rx_exec(rx, sub, (int)strlen(sub), 0, 1, caps)) {
        fails++; printf("  FAIL  /%s/ on \"%s\": no match\n", pat, sub);
    } else {
        int a = caps[grp * 2], b = caps[grp * 2 + 1];
        if (a < 0 || b < a || (int)strlen(want) != b - a ||
            strncmp(sub + a, want, (size_t)(b - a))) {
            fails++;
            printf("  FAIL  /%s/ group %d = \"%.*s\", wanted \"%s\"\n",
                   pat, grp, a < 0 ? 0 : b - a, a < 0 ? "" : sub + a, want);
        }
    }
    uc_rx_free(rx);
}

static void test_rx(void)
{
    char err[80];
    UcRx *rx;
    int caps[UC_RX_CAPS * 2];
    printf("regex:\n");

    rx_case("abc", "xxabcyy", 1, "abc");
    rx_case("^abc", "xxabc", 0, 0);
    rx_case("abc$", "xxabc", 1, "abc");
    rx_case("a.c", "a\nc", 0, 0);
    rx_case("a.c", "abc", 1, "abc");
    rx_case("a*", "aaab", 1, "aaa");
    rx_case("a*?b", "aaab", 1, "aaab");
    rx_case("a+", "baaa", 1, "aaa");
    rx_case("ab?c", "ac", 1, "ac");
    rx_case("ab?c", "abc", 1, "abc");
    rx_case("[a-cx]+", "zzabcxq", 1, "abcx");
    rx_case("[^a-z]+", "abc123def", 1, "123");
    rx_case("\\d{2,4}", "x12345", 1, "1234");
    rx_case("\\d{3}", "x12y", 0, 0);
    rx_case("a{2,}", "xaaaa", 1, "aaaa");
    rx_case("a{2,}", "xa", 0, 0);
    rx_case("a{0,2}b", "b", 1, "b");
    rx_case("(cat|dog|bird)s?", "two dogs", 1, "dogs");
    rx_case("\\bword\\b", "a word here", 1, "word");
    rx_case("\\bword\\b", "sword", 0, 0);
    rx_case("\\w+", "  hello_9 ", 1, "hello_9");
    rx_case("\\s+", "ab  cd", 1, "  ");
    rx_case("//.*", "int x; // note", 1, "// note");
    rx_case("\"(\\\\.|[^\"\\\\])*\"", "s = \"a\\\"b\" ;", 1, "\"a\\\"b\"");
    rx_case("0[xX][0-9a-fA-F]+", "v = 0xDEAD;", 1, "0xDEAD");
    rx_case("^\\s*#\\s*(include|define)\\b", "  # include <x>", 1, "  # include");
    rx_case("(?:ab)+", "xababy", 1, "abab");

    rx_group("(\\w+)\\s*=\\s*(\\d+)", "count = 42", 1, "count");
    rx_group("(\\w+)\\s*=\\s*(\\d+)", "count = 42", 2, "42");
    rx_group("(a)(b)?(c)", "ac", 3, "c");

    /* case folding */
    rx = uc_rx_compile("hello", 1, err, sizeof err);
    checks++;
    if (!rx || !uc_rx_exec(rx, "say HeLLo", 9, 0, 1, caps)) {
        fails++; printf("  FAIL  case-insensitive literal\n");
    }
    uc_rx_free(rx);
    rx = uc_rx_compile("[a-f]+", 1, err, sizeof err);
    checks++;
    if (!rx || !uc_rx_exec(rx, "ZZBCD", 5, 0, 1, caps) || caps[0] != 2) {
        fails++; printf("  FAIL  case-insensitive class\n");
    }
    uc_rx_free(rx);

    /* ---- the step budget: an undecided search is not "no match" ----------
     * (a, then a+ nested) against a long run of a with no b is the classic
     * catastrophic backtrack. uc_rx_exec folds the give-up into 0, which a
     * grammar wants; uc_rx_exec_ex says UC_RX_GAVEUP, which a search tool
     * must show rather than report "not found". */
    rx = uc_rx_compile("(a+)+b", 0, err, sizeof err);
    {   const char *s40 = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
        checks++;
        if (!rx || uc_rx_exec_ex(rx, s40, 40, 0, 1, caps) != UC_RX_GAVEUP) {
            fails++; printf("  FAIL  a catastrophic pattern gives up (exec_ex)\n");
        }
        checks++;
        if (!rx || uc_rx_exec(rx, s40, 40, 0, 1, caps) != 0) {
            fails++; printf("  FAIL  ...and is plain no-match through exec\n");
        }
        checks++;
        if (!rx || uc_rx_exec_ex(rx, "aab", 3, 0, 1, caps) != 1 || caps[0] != 0 || caps[1] != 3) {
            fails++; printf("  FAIL  exec_ex still matches what it can decide\n");
        }
        checks++;
        if (!rx || uc_rx_exec_ex(rx, "xyz", 3, 0, 1, caps) != 0) {
            fails++; printf("  FAIL  exec_ex no match is 0\n");
        } }
    uc_rx_free(rx);

    /* ---- lookaround (UCD-28) ---------------------------------------------
     * These four were refused outright until UCD-28. They are not a corner of
     * the syntax: lookahead appears in 49% of the patterns in Microsoft's
     * TypeScript grammar and negative lookahead in 48% of the C++ one, and a
     * rule whose regex will not compile is silently dropped from the grammar -
     * so the two biggest real grammars in the world used to load as about a
     * third of themselves. */

    /* positive lookahead: zero width, and it constrains what follows */
    rx_case("foo(?=bar)", "foobar", 1, "foo");
    rx_case("foo(?=bar)", "foobaz", 0, 0);
    rx_case("\\w+(?=\\s*=)", "count = 3", 1, "count");
    /* negative lookahead */
    rx_case("foo(?!bar)", "foobaz", 1, "foo");
    rx_case("foo(?!bar)", "foobar", 0, 0);
    rx_case("\\b(?!if\\b)[a-z]+", "if while", 1, "while");
    /* positive lookbehind - a body of a different width than the one before it */
    rx_case("(?<=\\$)\\w+", "cost $total", 1, "total");
    rx_case("(?<=\\$)\\w+", "cost total", 0, 0);   /* no '$' anywhere at all */
    rx_case("(?<=->)\\w+", "p->field", 1, "field");
    /* negative lookbehind */
    rx_case("(?<!\\.)\\bnew\\b", "a.new", 0, 0);
    rx_case("(?<!\\.)\\bnew\\b", "a new", 1, "new");
    /* alternation INSIDE a lookbehind, whose branches are different widths -
     * the case a fixed-width lookbehind gets wrong */
    rx_case("(?<=ab|xyz)Q", "xyzQ", 1, "Q");
    rx_case("(?<=ab|xyz)Q", "abQ", 1, "Q");
    rx_case("(?<=ab|xyz)Q", "zzQ", 0, 0);
    /* lookahead nested inside a lookbehind */
    rx_case("(?<=a(?=b)b)c", "abc", 1, "c");
    /* `^` INSIDE a lookbehind.  A lookbehind starts its sub-match at a LOWER
     * position than its caller, so it is the only construct that can reach
     * index 0 from a match attempt that began somewhere else - and the
     * line-start flag used to describe the attempt's start rather than index
     * 0, so this could not match. */
    rx_case("(?<=^a)b", "ab", 1, "b");
    rx_case("(?<=^a)b", "xab", 0, 0);
    /* a lookaround under a quantifier still copies correctly ({n,m} is a
     * memcpy of the atom's program, so a relative jump inside it must stay
     * relative) */
    rx_case("(?:(?=[abc])[a-z]){3}", "abcd", 1, "abc");
    rx_case("(?:(?=[abc])[a-z]){3}", "abzd", 0, 0);
    /* zero-width really is zero width: the lookahead must not consume the `=` */
    rx_group("(\\w+)(?=\\s*=)\\s*=\\s*(\\d+)", "n = 42", 2, "42");

    /* ---- backreferences ---------------------------------------------------
     * Under 1% of real grammar patterns, and nearly free here because a
     * backtrack frame already carries a full capture snapshot. */
    rx_case("(ab)\\1", "abab", 1, "abab");
    rx_case("(ab)\\1", "abcd", 0, 0);
    rx_case("<(\\w+)>.*</\\1>", "<b>hi</b>", 1, "<b>hi</b>");
    rx_case("<(\\w+)>.*</\\1>", "<b>hi</i>", 0, 0);
    /* a group that never participated must FAIL a backreference, not match the
     * empty string - otherwise every optional group becomes a wildcard */
    rx_case("(?:(a)|b)\\1", "bb", 0, 0);
    rx_case("(?:(a)|b)\\1", "aa", 1, "aa");
    /* a forward reference can never match, so it is still refused */
    ck(uc_rx_compile("\\1(a)", 0, err, sizeof err) == 0,
       "a forward backreference is refused");

    /* ---- inline flags -----------------------------------------------------
     * `(?i)` used to be parsed as a group containing the LITERAL letter i,
     * which matched nothing and said nothing. */
    rx_case("(?i)HELLO", "hello", 1, "hello");
    rx_case("(?i:abc)DEF", "ABCDEF", 1, "ABCDEF");
    rx_case("(?i:abc)DEF", "ABCdef", 0, 0);   /* the flag dies with the group */

    /* ---- extended mode, `(?x)` --------------------------------------------
     * 42 of TypeScript's patterns are written this way, laid out over a dozen
     * lines with comments in them.  Accepting the flag and treating the layout
     * as literal text is WORSE than refusing it: the rule compiles and then
     * never matches, so the text is coloured by whatever rule comes next
     * rather than left alone. */
    rx_case("(?x) a  b   # a trailing comment", "ab", 1, "ab");
    rx_case("(?x)\n  foo\n  bar\n", "foobar", 1, "foobar");
    rx_case("(?x) a \\  b", "a b", 1, "a b");   /* an ESCAPED space is a space */
    rx_case("(?x:a b)c", "abc", 1, "abc");
    rx_case("(?x:a b) c", "abc", 0, 0);        /* the flag dies with the group */

    /* ---- constructs that must not be SWALLOWED ----------------------------
     * Each of these used to compile to something quietly different from what
     * it says, which is the failure mode a compile error protects you from. */
    /* An atomic group.  Its body was being eaten as if `>abc` were flag
     * letters, so `(?>abc)d` compiled to `d` and matched "d". */
    rx_case("(?>abc)d", "abcd", 1, "abcd");
    /* Possessive quantifiers, which Microsoft's C++ grammar writes throughout.
     * The `+` was left unconsumed and became a LITERAL plus, so the rule
     * demanded a '+' character that is not in the text. */
    rx_case("\\s*+x", "   x", 1, "   x");
    rx_case("[^*]++y", "aay", 1, "aay");
    rx_case("a?+b", "ab", 1, "ab");
    rx_case("a{1,3}+b", "aab", 1, "aab");
    /* And a group form nobody has taught it yet must FAIL, loudly, rather than
     * have its body consumed as flags. */
    ck(uc_rx_compile("(?'name'x)", 0, err, sizeof err) == 0,
       "an unknown group type is refused, not swallowed");

    /* ---- POSIX classes and \h --------------------------------------------- */
    rx_case("[[:digit:]]+", "abc123", 1, "123");
    rx_case("[[:alpha:]]+", "123abc", 1, "abc");
    rx_case("[[:space:]]+", "a  b", 1, "  ");
    rx_case("\\h+", "zz 1aF9", 1, "1aF9");

    /* ---- \G ---------------------------------------------------------------
     * anchors at the position the SEARCH was told to start from, which for a
     * grammar is where the previous rule left off. */
    {
        UcRx *g = uc_rx_compile("\\Gab", 0, err, sizeof err);
        checks++;
        if (!g) { fails++; printf("  FAIL  \\G did not compile: %s\n", err); }
        else {
            int c1[UC_RX_CAPS * 2];
            int at0 = uc_rx_exec(g, "xxab", 4, 0, 1, c1);
            int at2 = uc_rx_exec(g, "xxab", 4, 2, 0, c1);
            checks++;
            if (at0) { fails++; printf("  FAIL  \\Gab matched away from the start point\n"); }
            if (!at2) { fails++; printf("  FAIL  \\Gab did not match AT the start point\n"); }
            uc_rx_free(g);
        }
    }

    /* ---- named groups ----------------------------------------------------- */
    rx_group("(?<word>\\w+)\\s+(\\w+)", "hello there", 1, "hello");
    rx_group("(?<word>\\w+)\\s+(?<rest>\\w+)", "hello there", 2, "there");

    /* A lookaround must not be able to recurse the C stack without a bound.
     * The cap fails the lookaround rather than ignoring it: ignoring turns
     * `(?!x)` into "always", which is a silently WRONG match. */
    rx_case("(?=(?=(?=(?=(?=(?=(?=(?=(?=(?=a)a)a)a)a)a)a)a)a)a)a", "a", 0, 0);

    /* a pathological pattern must return, not hang */
    rx = uc_rx_compile("(a+)+b", 0, err, sizeof err);
    checks++;
    if (rx) {
        uc_rx_exec(rx, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 30, 0, 1, caps);
        uc_rx_free(rx);
        printf("  ok    catastrophic pattern returned\n");
    } else { fails++; printf("  FAIL  (a+)+b did not compile\n"); }
}


/* ---- the line diff (UCD-29) ------------------------------------------------
 *
 * The gutter's whole claim rests on this, and a diff is the classic piece of
 * code that is easy to write plausibly and hard to write correctly: the
 * failures are not crashes, they are marks in the wrong place, which look
 * like a rendering problem three files away.  So every case here is stated as
 * the STRING the gutter should paint - one character per line, '.' for clean,
 * 'M' modified, 'A' added, 'D' deletions hanging above - and compared whole.
 */
static void diff_case(const char *a, const char *b, const char *want)
{
    unsigned char f[64];
    char got[65];
    int n = uc_diff_nlines(b, (int)strlen(b)), i;
    checks++;
    if (n > 64) { fails++; printf("  FAIL  diff case too long\n"); return; }
    if (!uc_diff_lines(a, (int)strlen(a), b, (int)strlen(b), f, n, 0, 0)) {
        fails++; printf("  FAIL  diff refused: %s\n", want);
        return;
    }
    for (i = 0; i < n; i++) {
        got[i] = (f[i] & UC_DIFF_MODIFIED) ? 'M' :
                 (f[i] & UC_DIFF_ADDED)    ? 'A' : '.';
        if (f[i] & UC_DIFF_DELETED) got[i] = (got[i] == '.') ? 'D' : 'X';
    }
    got[n] = 0;
    if (strcmp(got, want)) {
        fails++;
        printf("  FAIL  diff: wanted %s, got %s\n", want, got);
    }
}

static void test_diff(void)
{
    /* 1000 lines of "other %d\n" is 9,890 bytes - a byte per line more than
     * "line %d\n", which is the kind of arithmetic that is wrong in silence
     * until _FORTIFY aborts the process with the buffered output still
     * unflushed, so nothing at all prints and every earlier test looks like
     * the suspect. */
    char big[11000], big2[11000];
    unsigned char flags[1100];
    int i, add = 0, rem = 0, at;

    printf("diff:\n");

    /* the shapes the gutter is for */
    diff_case("a\nb\nc\n", "a\nb\nc\n",        "....");
    diff_case("a\nb\nc\n", "a\nB\nc\n",        ".M..");
    diff_case("a\nb\nc\n", "a\nb\nX\nc\n",     "..A..");
    diff_case("a\nb\nc\n", "a\nc\n",           ".D.");
    diff_case("",          "a\n",              "A.");

    /* THE BUG THIS TASK EXISTS TO FIX.  One line inserted near the top used
     * to mark every line below it, because the old check compared line N with
     * line N of the snapshot.  A real diff marks exactly the new line. */
    diff_case("a\nb\nc\nd\ne\nf\n", "a\nX\nb\nc\nd\ne\nf\n", ".A......");

    /* A deletion likewise must not smear.  The mark hangs on the line that
     * moved up into the gap. */
    diff_case("a\nb\nc\nd\ne\n", "a\nb\nd\ne\n", "..D..");

    /* An edit is a deletion against an insertion, and has to be recognised as
     * ONE thing.  Two lines replaced by two are two modified lines - not two
     * additions under a deletion marker. */
    diff_case("a\nb\nc\nd\n", "a\nX\nY\nd\n", ".MM..");
    /* Three replaced by one: one modified line, and the two surplus deletions
     * hang above the line that follows. */
    diff_case("a\nb\nc\nd\ne\n", "a\nX\ne\n", ".MD.");
    /* One replaced by three: one modified and two added. */
    diff_case("a\nb\nc\n", "a\nX\nY\nZ\nc\n", ".MAA..");

    /* Changes at the very edges, where the prefix/suffix trim has nothing to
     * bite on. */
    diff_case("a\nb\n", "X\nb\n",   "M..");
    diff_case("a\nb\n", "a\nX\n",   ".M.");
    diff_case("a\nb\n", "a\nb\nX\n", "..A.");
    /* Cut off the end there is nowhere below to hang the mark, so it goes on
     * the last line rather than nowhere. */
    diff_case("a\nb\nc\n", "a\n",   ".D");

    /* Moved text: a line diff sees a deletion where the line was and an
     * addition where it went, which is all it should claim to see. */
    diff_case("x\na\nb\nc\n", "a\nb\nc\nx\n", "D..A.");

    /* A file with no trailing newline against one that has it: the empty last
     * line is the difference and it is the only line marked. */
    diff_case("a\nb", "a\nb\n", "..A");

    /* CRLF.  git hands the blob back raw, so a CRLF repository's baseline has
     * a '\r' on every line while the buffer does not.  If those are compared
     * byte for byte the whole file reads as modified. */
    diff_case("a\r\nb\r\nc\r\n", "a\nb\nc\n", "....");
    diff_case("a\r\nb\r\nc\r\n", "a\nB\nc\n", ".M..");

    /* Nothing in common at all, and the same number of lines: three deletions
     * pair off against three insertions, so this is three modified lines and
     * not a deletion marker anywhere. */
    diff_case("a\nb\nc", "x\ny\nz", "MMM");

    /* Counted the way `git diff --numstat` counts: a modified line is one
     * added and one removed. */
    checks++;
    if (!uc_diff_lines("a\nb\nc\n", 6, "a\nX\nY\nc\n", 8, flags, 5, &add, &rem) ||
        add != 2 || rem != 1) {
        fails++;
        printf("  FAIL  numstat: wanted +2 -1, got +%d -%d\n", add, rem);
    }

    /* The empty cases, which is where an off-by-one lives if there is one. */
    diff_case("",   "",   ".");
    diff_case("a",  "a",  ".");
    diff_case("a",  "",   "M");
    diff_case("",   "a",  "M");

    /* Scale, and the shape that used to need O(D^2) memory: a thousand lines
     * with one changed in the middle, then a thousand lines with NOTHING in
     * common, which is the worst case the linear-space refinement exists for.
     * Both have to finish; the second must not be marked as anything less
     * than wholesale. */
    big[0] = 0;
    for (i = 0; i < 1000; i++) {
        int n = (int)strlen(big);
        sprintf(big + n, "line %d\n", i);
    }
    strcpy(big2, big);
    at = (int)(strstr(big2, "line 500\n") - big2);
    memcpy(big2 + at, "LINE 500\n", 9);
    checks++;
    if (!uc_diff_lines(big, (int)strlen(big), big2, (int)strlen(big2),
                       flags, 1001, &add, &rem) ||
        add != 1 || rem != 1 || !(flags[500] & UC_DIFF_MODIFIED)) {
        fails++;
        printf("  FAIL  1000 lines, one changed: +%d -%d flag %d\n",
               add, rem, flags[500]);
    } else {
        printf("  ok    1000 lines, one changed in the middle\n");
    }

    big2[0] = 0;
    for (i = 0; i < 1000; i++) {
        int n = (int)strlen(big2);
        sprintf(big2 + n, "other %d\n", i);
    }
    checks++;
    if (!uc_diff_lines(big, (int)strlen(big), big2, (int)strlen(big2),
                       flags, 1001, &add, &rem) || add != 1000 || rem != 1000) {
        fails++;
        printf("  FAIL  1000 lines, nothing in common: +%d -%d\n", add, rem);
    } else {
        printf("  ok    1000 lines with nothing in common, in linear space\n");
    }

    /* A capacity SMALLER than the file must not be written past.  The gutter
     * sizes its array from uc_line_count() and the two counts have to agree,
     * but a diff that trusts that is a buffer overrun waiting for the day
     * they do not. */
    memset(flags, 0xEE, sizeof flags);
    checks++;
    if (!uc_diff_lines("a\nb\nc\nd\n", 8, "X\nY\nZ\nW\n", 8, flags, 2, 0, 0)) {
        fails++; printf("  FAIL  diff refused a short capacity\n");
    } else if (flags[2] != 0xEE) {
        fails++; printf("  FAIL  diff wrote past the capacity it was given\n");
    }

    uc_diff_free_scratch();
}

/* ---- hunks (UCD-30) --------------------------------------------------------
 *
 * The same edit script the gutter reads, grouped into the runs a diff view
 * shows and "stage this hunk" acts on.  Stated as "a0,an b0,bn" per hunk so a
 * wrong boundary is visible rather than merely a wrong count. */
static void hunk_case(const char *a, const char *b, const char *want)
{
    UcDiffHunk h[16];
    char got[160];
    int n = uc_diff_hunks(a, (int)strlen(a), b, (int)strlen(b), h, 16), i, at = 0;
    checks++;
    if (n < 0) { fails++; printf("  FAIL  hunks refused: %s\n", want); return; }
    got[0] = 0;
    for (i = 0; i < n && i < 16; i++)
        at += sprintf(got + at, "%s%d,%d %d,%d", i ? " | " : "",
                      h[i].a0, h[i].an, h[i].b0, h[i].bn);
    if (strcmp(got, want)) {
        fails++;
        printf("  FAIL  hunks: wanted [%s], got [%s]\n", want, got);
    }
}

static void test_hunks(void)
{
    UcDiffHunk h[4];
    int n;
    printf("hunks:\n");

    hunk_case("a\nb\nc\n", "a\nb\nc\n", "");
    /* one line replaced: one baseline line became one current line */
    hunk_case("a\nb\nc\n", "a\nB\nc\n", "1,1 1,1");
    /* a pure insertion takes no baseline lines */
    hunk_case("a\nb\nc\n", "a\nX\nb\nc\n", "1,0 1,1");
    /* a pure deletion produces no current lines */
    hunk_case("a\nb\nc\n", "a\nc\n", "1,1 1,0");
    /* two separate runs stay two hunks, and are NOT merged for being close -
     * the granularity offered for staging is the granularity of the change */
    hunk_case("a\nb\nc\nd\ne\n", "a\nB\nc\nD\ne\n", "1,1 1,1 | 3,1 3,1");
    /* a deletion sitting against an insertion is ONE hunk, which is what
     * `git apply` wants under one @@ header - not a deletion hunk followed by
     * an insertion hunk that would each need their own patch */
    hunk_case("a\nb\nc\nd\n", "a\nX\nY\nd\n", "1,2 1,2");
    /* changes at the very edges */
    hunk_case("a\nb\n", "X\nb\n", "0,1 0,1");
    hunk_case("a\nb\nc\n", "a\n", "1,2 1,0");

    /* The count is the TRUE count even when it will not fit, so a caller can
     * tell "four hunks" from "four and I ran out of room". */
    n = uc_diff_hunks("a\nb\nc\nd\ne\nf\ng\nh\ni\n", 18,
                      "A\nb\nC\nd\nE\nf\nG\nh\nI\n", 18, h, 2);
    checks++;
    if (n != 5) { fails++; printf("  FAIL  hunk count with cap 2: got %d, want 5\n", n); }
    else printf("  ok    the count is the real count, not the capacity\n");

    /* -1 is "could not diff", which is not 0 ("no changes") - a caller that
     * conflates them draws a clean file for a file it failed to read. */
    checks++;
    if (uc_diff_hunks("a\n", 2, 0, 0, h, 4) != -1) {
        fails++; printf("  FAIL  a refused diff did not answer -1\n");
    }
    uc_diff_free_scratch();
}

/* ---- the request-body appenders (UCD-57) ---------------------------------
 * uc_http.c reaches the network, but these four are pure string work and are
 * what every AI request is built out of.  They had no coverage, and the one
 * that mattered was silently wrong.
 *
 * The stubs below exist only to satisfy the linker - nothing in this suite
 * opens a socket - and their signatures are copied from core/uc_net.h rather
 * than guessed, because a stub that merely COMPILES against a wrong prototype
 * is undefined behaviour dressed as a test. */
#include "uc_http.h"
#include "uc_net.h"

int  uc_net_resolve(const char *host, unsigned char ip[4])
{ (void)host; (void)ip; return -1; }
int  uc_net_resolve_begin(const char *host, unsigned char ip[4])
{ (void)host; (void)ip; return -1; }
int  uc_net_resolve_poll(unsigned char ip[4])          { (void)ip; return -1; }
void uc_net_resolve_end(void)                          { }
int  uc_net_open_error(void)                           { return 0; }
const char *uc_net_error(uc_conn *c)                   { (void)c; return ""; }
uc_conn *uc_tls_open(const unsigned char ip[4], unsigned short port,
                     const char *sni)
{ (void)ip; (void)port; (void)sni; return 0; }
int  uc_tls_poll(uc_conn *c)                           { (void)c; return -1; }
int  uc_tls_send(uc_conn *c, const void *d, int n)
{ (void)c; (void)d; (void)n; return -1; }
int  uc_tls_recv(uc_conn *c, void *b, int cap)
{ (void)c; (void)b; (void)cap; return -1; }
void uc_tls_free(uc_conn *c)                           { (void)c; }

static void test_buf(void)
{
    char b[64];
    int p = 0;

    printf("\nrequest-body appenders\n");

    /* THE BUG. A bare value here is not a smaller bug than a wrong value: it
     * is a 400 from the server for every request the product ever sends. */
    p = 0;
    uc_buf_raw(b, &p, sizeof b, "{\"model\":");
    uc_buf_json(b, &p, sizeof b, "claude-sonnet-5");
    uc_buf_raw(b, &p, sizeof b, "}");
    checks++;
    if (strcmp(b, "{\"model\":\"claude-sonnet-5\"}")) {
        fails++;
        printf("  FAIL  uc_buf_json did not quote: %s\n", b);
    } else printf("  ok    uc_buf_json quotes the value it escapes\n");

    /* An embedded quote must be escaped INSIDE the delimiters, not close them. */
    p = 0;
    uc_buf_json(b, &p, sizeof b, "a\"b");
    checks++;
    if (strcmp(b, "\"a\\\"b\"")) {
        fails++; printf("  FAIL  embedded quote: %s\n", b);
    } else printf("  ok    an embedded quote is escaped, not a delimiter\n");

    /* NULL is the empty string, and still a STRING - a bare nothing after a
     * colon is the same malformed body by another route. */
    p = 0;
    uc_buf_json(b, &p, sizeof b, 0);
    checks++;
    if (strcmp(b, "\"\"")) {
        fails++; printf("  FAIL  NULL did not become an empty string: %s\n", b);
    } else printf("  ok    NULL is an empty JSON string\n");

    /* The cursor is the length, and it never runs past cap. */
    p = 0;
    uc_buf_json(b, &p, 4, "abcdefghij");
    checks++;
    if (p > 4 || b[p] != 0) {
        fails++; printf("  FAIL  overflowed its cap: p=%d\n", p);
    } else printf("  ok    a value larger than the buffer is truncated in bounds\n");
}

int main(void)
{
    test_json();
    test_rx();
    test_diff();
    test_hunks();
    test_buf();
    printf("\n%d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
