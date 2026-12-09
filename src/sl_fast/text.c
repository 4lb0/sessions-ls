/* text.c — the small slice of Unicode the non-interactive modes need.
 *
 * Matching only relies on Python's norm() (collapse whitespace, strip,
 * casefold) to compare a pane title against a session title, and on a
 * "word character" test for the Claude pane-hint prefix strip.
 *
 * The casefold here is algorithmic for ASCII, Latin-1 Supplement, Latin
 * Extended-A/B basics, Greek and Cyrillic; fold_text() additionally drops
 * the accents of the Latin precomposed letters (Latin-1 + Extended-A).
 * Scripts outside those ranges are compared unchanged, which is the
 * documented limitation versus the Python unicodedata tables.  Nothing is
 * locale dependent: no setlocale() call anywhere in this binary.
 */
#include "common.h"

#include <stdlib.h>
#include <string.h>

bool sl_is_space(uint32_t cp)
{
    if (cp == 0x20 || (cp >= 0x09 && cp <= 0x0d))
        return true;
    if (cp >= 0x1c && cp <= 0x1f)
        return true;
    if (cp == 0x85 || cp == 0xa0 || cp == 0x1680)
        return true;
    if (cp >= 0x2000 && cp <= 0x200a)
        return true;
    if (cp == 0x2028 || cp == 0x2029 || cp == 0x202f || cp == 0x205f ||
        cp == 0x3000)
        return true;
    return false;
}

/* Approximates Python's re \w (letters, digits, underscore). */
bool sl_is_word(uint32_t cp)
{
    if (cp < 0x80) {
        return (cp >= '0' && cp <= '9') || (cp >= 'a' && cp <= 'z') ||
               (cp >= 'A' && cp <= 'Z') || cp == '_';
    }
    if (cp >= 0x00aa && cp <= 0x00b5)
        return true; /* ª µ (and ² ³ ¹) */
    if (cp >= 0x00b8 && cp <= 0x00ff)
        return true;
    if (cp >= 0x0100 && cp <= 0x02af)
        return true; /* Latin Extended-A/B, IPA */
    if (cp >= 0x0370 && cp <= 0x052f)
        return true; /* Greek, Cyrillic */
    if (cp >= 0x0530 && cp <= 0x06ff)
        return true; /* Armenian .. Arabic */
    if (cp >= 0x0900 && cp <= 0x0dff)
        return true; /* Indic */
    if (cp >= 0x0e00 && cp <= 0x0eff)
        return true;
    if (cp >= 0x10a0 && cp <= 0x11ff)
        return true;
    if (cp >= 0x1e00 && cp <= 0x1fff)
        return true;
    if (cp >= 0x2c60 && cp <= 0x2c7f)
        return true;
    if (cp >= 0x3040 && cp <= 0x30ff)
        return true; /* kana */
    if (cp >= 0x3400 && cp <= 0x9fff)
        return true; /* CJK */
    if (cp >= 0xa000 && cp <= 0xa4cf)
        return true;
    if (cp >= 0xac00 && cp <= 0xd7af)
        return true; /* Hangul */
    if (cp >= 0xf900 && cp <= 0xfb4f)
        return true;
    if (cp >= 0xfe70 && cp <= 0xfeff)
        return true;
    if (cp >= 0xff10 && cp <= 0xff19)
        return true;
    if (cp >= 0xff21 && cp <= 0xff3a)
        return true;
    if (cp >= 0xff41 && cp <= 0xff5a)
        return true;
    return false;
}

void sl_strip_bounds_n(const char *s, size_t n, size_t *start, size_t *end)
{
    size_t i = 0, last = 0;
    *start = 0;
    *end = 0;
    if (!s) {
        *start = *end = 0;
        return;
    }
    while (i < n) {
        uint32_t cp = sl_utf8_next(s, n, &i);
        if (!sl_is_space(cp))
            break;
        *start = i;
    }
    /* If everything was whitespace, start == n. */
    i = 0;
    while (i < n) {
        uint32_t cp = sl_utf8_next(s, n, &i);
        if (!sl_is_space(cp))
            last = i;
    }
    *end = last;
    if (*start > *end)
        *start = *end;
}

void sl_strip_bounds(const char *s, size_t *start, size_t *end)
{
    if (!s) {
        *start = *end = 0;
        return;
    }
    sl_strip_bounds_n(s, strlen(s), start, end);
}

char *sl_strip_dup(const char *s)
{
    size_t a, b;
    sl_strip_bounds(s, &a, &b);
    return xstrndup(s + a, b - a);
}

char *sl_ascii_lower(const char *s)
{
    size_t n, i;
    char *out;
    if (!s)
        return xstrdup("");
    n = strlen(s);
    out = xmalloc(n + 1);
    for (i = 0; i < n; i++) {
        char c = s[i];
        out[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    out[n] = '\0';
    return out;
}

/* One codepoint of full case folding (UTF-8, so 1:many is allowed). */
static void casefold_cp(sbuf *out, uint32_t cp)
{
    if (cp < 0x80) {
        if (cp >= 'A' && cp <= 'Z')
            cp = cp - 'A' + 'a';
        sl_utf8_encode(out, cp);
        return;
    }
    if (cp == 0x00df) { /* ß -> ss */
        sb_adds(out, "ss");
        return;
    }
    if (cp == 0x0130) { /* İ -> i + combining dot above */
        sb_adds(out, "i\xcc\x87");
        return;
    }
    if (cp == 0x0131) { /* dotless i stays */
        sb_adds(out, "\xc4\xb1");
        return;
    }
    if (cp == 0x017f) { /* ſ -> s */
        sb_addc(out, 's');
        return;
    }
    if (cp == 0x0178) { /* Ÿ -> ÿ */
        sl_utf8_encode(out, 0x00ff);
        return;
    }
    if (cp == 0x03c2) { /* final sigma -> sigma */
        sl_utf8_encode(out, 0x03c3);
        return;
    }
    if (cp >= 0x00c0 && cp <= 0x00de && cp != 0x00d7) {
        sl_utf8_encode(out, cp + 0x20);
        return;
    }
    if (cp >= 0x0100 && cp <= 0x017e && ((cp - 0x0100) % 2) == 0) {
        sl_utf8_encode(out, cp + 1);
        return;
    }
    if (cp >= 0x0180 && cp <= 0x024f && ((cp - 0x0180) % 2) == 0 &&
        cp != 0x0180 && cp != 0x0181 && cp != 0x0182 && cp != 0x0186 &&
        cp != 0x0187 && cp != 0x018a && cp != 0x018e && cp != 0x018f &&
        cp != 0x0190 && cp != 0x0191 && cp != 0x0193 && cp != 0x0194 &&
        cp != 0x0196 && cp != 0x0197 && cp != 0x0198 && cp != 0x019c &&
        cp != 0x019d && cp != 0x019f && cp != 0x01a0 && cp != 0x01a2 &&
        cp != 0x01a4 && cp != 0x01a6 && cp != 0x01a7 && cp != 0x01a9 &&
        cp != 0x01ac && cp != 0x01ae && cp != 0x01af && cp != 0x01b1 &&
        cp != 0x01b2 && cp != 0x01b3 && cp != 0x01b5 && cp != 0x01b7 &&
        cp != 0x01b8 && cp != 0x01bc) {
        /* Latin Extended-B: the even/odd pairing holds for most letters. */
        sl_utf8_encode(out, cp + 1);
        return;
    }
    if (cp >= 0x1e00 && cp <= 0x1efe && ((cp - 0x1e00) % 2) == 0) {
        sl_utf8_encode(out, cp + 1);
        return;
    }
    if (cp >= 0x0391 && cp <= 0x03a1) {
        sl_utf8_encode(out, cp + 0x20);
        return;
    }
    if (cp >= 0x03a3 && cp <= 0x03ab) {
        sl_utf8_encode(out, cp + 0x20);
        return;
    }
    if (cp == 0x0386) {
        sl_utf8_encode(out, 0x03ac);
        return;
    }
    if (cp >= 0x0388 && cp <= 0x038a) {
        sl_utf8_encode(out, cp + 0x25);
        return;
    }
    if (cp == 0x038c) {
        sl_utf8_encode(out, 0x03cc);
        return;
    }
    if (cp >= 0x038e && cp <= 0x038f) {
        sl_utf8_encode(out, cp + 0x3f);
        return;
    }
    if (cp >= 0x0400 && cp <= 0x040f) {
        sl_utf8_encode(out, cp + 0x50);
        return;
    }
    if (cp >= 0x0410 && cp <= 0x042f) {
        sl_utf8_encode(out, cp + 0x20);
        return;
    }
    if (cp >= 0x0460 && cp <= 0x04bf && ((cp - 0x0460) % 2) == 0) {
        sl_utf8_encode(out, cp + 1);
        return;
    }
    sl_utf8_encode(out, cp);
}

char *sl_casefold(const char *s)
{
    sbuf out;
    size_t len, i = 0;
    sb_init(&out);
    if (!s)
        return sb_take(&out);
    len = strlen(s);
    while (i < len) {
        uint32_t cp = sl_utf8_next(s, len, &i);
        casefold_cp(&out, cp);
    }
    return sb_take(&out);
}

/* Base letter of a Latin precomposed character, or 0 when it has none.
 * `extra` receives multi-character expansions ("ae", "ss", ...). */
static uint32_t latin_base(uint32_t cp, const char **extra)
{
    static const char exta[128] = {
        /* 0x100 */ 'a', 'a', 'a', 'a', 'a', 'a', 'c', 'c',
        /* 0x108 */ 'c', 'c', 'c', 'c', 'c', 'c', 'd', 'd',
        /* 0x110 */ 'd', 'd', 'e', 'e', 'e', 'e', 'e', 'e',
        /* 0x118 */ 'e', 'e', 'e', 'e', 'g', 'g', 'g', 'g',
        /* 0x120 */ 'g', 'g', 'g', 'g', 'h', 'h', 'h', 'h',
        /* 0x128 */ 'i', 'i', 'i', 'i', 'i', 'i', 'i', 'i',
        /* 0x130 */ 'i', '?', '?', '?', 'j', 'j', 'k', 'k',
        /* 0x138 */ 'k', 'l', 'l', 'l', 'l', 'l', 'l', 'l',
        /* 0x140 */ 'l', 'l', 'l', 'n', 'n', 'n', 'n', 'n',
        /* 0x148 */ 'n', 'n', '?', '?', 'o', 'o', 'o', 'o',
        /* 0x150 */ 'o', 'o', '?', '?', 'r', 'r', 'r', 'r',
        /* 0x158 */ 'r', 'r', 's', 's', 's', 's', 's', 's',
        /* 0x160 */ 's', 's', 't', 't', 't', 't', 't', 't',
        /* 0x168 */ 'u', 'u', 'u', 'u', 'u', 'u', 'u', 'u',
        /* 0x170 */ 'u', 'u', 'u', 'u', 'w', 'w', 'y', 'y',
        /* 0x178 */ 'y', 'z', 'z', 'z', 'z', 'z', 'z', 's'
    };
    _Static_assert(sizeof exta == 128, "exta must cover U+0100..U+017F");
    *extra = NULL;
    if (cp == 0x0132 || cp == 0x0133) { /* Ĳ ĳ */
        *extra = "ij";
        return 0;
    }
    if (cp == 0x0152 || cp == 0x0153) { /* Œ œ */
        *extra = "oe";
        return 0;
    }
    if (cp >= 0x00c0 && cp <= 0x00c5)
        return 'a';
    if (cp == 0x00c6) {
        *extra = "ae";
        return 0;
    }
    if (cp == 0x00c7)
        return 'c';
    if (cp >= 0x00c8 && cp <= 0x00cb)
        return 'e';
    if (cp >= 0x00cc && cp <= 0x00cf)
        return 'i';
    if (cp == 0x00d0)
        return 'd';
    if (cp == 0x00d1)
        return 'n';
    if (cp >= 0x00d2 && cp <= 0x00d6)
        return 'o';
    if (cp == 0x00d8)
        return 'o';
    if (cp >= 0x00d9 && cp <= 0x00dc)
        return 'u';
    if (cp == 0x00dd)
        return 'y';
    if (cp == 0x00de) {
        *extra = "th";
        return 0;
    }
    if (cp == 0x00df) {
        *extra = "ss";
        return 0;
    }
    if (cp >= 0x00e0 && cp <= 0x00e5)
        return 'a';
    if (cp == 0x00e6) {
        *extra = "ae";
        return 0;
    }
    if (cp == 0x00e7)
        return 'c';
    if (cp >= 0x00e8 && cp <= 0x00eb)
        return 'e';
    if (cp >= 0x00ec && cp <= 0x00ef)
        return 'i';
    if (cp == 0x00f0)
        return 'd';
    if (cp == 0x00f1)
        return 'n';
    if (cp >= 0x00f2 && cp <= 0x00f6)
        return 'o';
    if (cp == 0x00f8)
        return 'o';
    if (cp >= 0x00f9 && cp <= 0x00fc)
        return 'u';
    if (cp == 0x00fd || cp == 0x00ff)
        return 'y';
    if (cp == 0x00fe) {
        *extra = "th";
        return 0;
    }
    if (cp >= 0x0100 && cp <= 0x017f) {
        char c = exta[cp - 0x0100];
        if (c == '?')
            return 0;
        return (uint32_t)c;
    }
    return 0;
}

char *sl_norm(const char *s)
{
    sbuf tmp;
    char *collapsed, *folded;
    size_t len, i = 0;
    bool pending_space = false;

    sb_init(&tmp);
    if (!s)
        return sb_take(&tmp);
    len = strlen(s);
    while (i < len) {
        uint32_t cp = sl_utf8_next(s, len, &i);
        if (sl_is_space(cp)) {
            if (tmp.len)
                pending_space = true;
            continue;
        }
        if (pending_space) {
            sb_addc(&tmp, ' ');
            pending_space = false;
        }
        sl_utf8_encode(&tmp, cp);
    }
    collapsed = sb_take(&tmp);
    folded = sl_casefold(collapsed);
    free(collapsed);
    return folded;
}

char *sl_fold_text(const char *s)
{
    sbuf out;
    size_t len, i = 0;
    sb_init(&out);
    if (!s)
        return sb_take(&out);
    len = strlen(s);
    while (i < len) {
        uint32_t cp = sl_utf8_next(s, len, &i);
        const char *extra = NULL;
        uint32_t base;
        /* The NFKD decompositions that show up in real titles. */
        if (cp == 0x2026) { /* … -> ... */
            sb_adds(&out, "...");
            continue;
        }
        if (cp == 0x3000) {
            sb_addc(&out, ' ');
            continue;
        }
        if (cp >= 0xff01 && cp <= 0xff5e) { /* fullwidth ASCII */
            cp -= 0xfee0;
        } else if (cp >= 0xfb00 && cp <= 0xfb06) {
            static const char *ligs[7] = {"ff", "fi", "fl", "ffi",
                                          "ffl", "st", "st"};
            sb_adds(&out, ligs[cp - 0xfb00]);
            continue;
        }
        base = latin_base(cp, &extra);
        if (extra) {
            sb_adds(&out, extra);
            continue;
        }
        if (base) {
            casefold_cp(&out, base);
            continue;
        }
        casefold_cp(&out, cp);
    }
    return sb_take(&out);
}

bool sl_ends_with(const char *s, const char *suffix)
{
    size_t ls, lf;
    if (!s || !suffix)
        return false;
    ls = strlen(s);
    lf = strlen(suffix);
    return lf <= ls && memcmp(s + ls - lf, suffix, lf) == 0;
}
