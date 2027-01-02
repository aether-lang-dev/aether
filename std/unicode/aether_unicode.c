/* std.unicode — Unicode normalization, case/accent folding, and
 * grapheme-cluster-aware length/substring, over the vendored utf8proc
 * (std/unicode/utf8proc, v2.12.0, MIT).
 *
 * The byte-indexed operations in std.string cut multi-byte characters; these
 * are codepoint- and grapheme-correct. Returned strings are managed
 * AetherStrings (string_new_with_length), so the heap-string tracker owns and
 * frees them like any other std return. */
#include "aether_unicode.h"
#include "utf8proc/utf8proc.h"
#include "../string/aether_string.h" /* string_new_with_length — return managed strings */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* A growable byte buffer, for map_to_string's invalid-input path and map_code_points. */
typedef struct { char* p; size_t n, cap; } map_buf;
static int map_buf_put(map_buf* b, const void* src, size_t len) {
    if (b->n + len > b->cap) {
        size_t cap = b->cap ? b->cap : 64;
        while (cap < b->n + len) cap *= 2;
        char* grown = (char*)realloc(b->p, cap);
        if (!grown) return 0;
        b->p = grown;
        b->cap = cap;
    }
    memcpy(b->p + b->n, src, len);
    b->n += len;
    return 1;
}

/* Run utf8proc_map over `input` with `options` and hand the result back as a
 * managed AetherString. utf8proc_map malloc()s a fresh NUL-terminated UTF-8
 * buffer; we copy it into a managed string and free the utf8proc buffer, so
 * ownership is uniform with the rest of std.
 *
 * Input that is not valid UTF-8 is mapped run by run: each maximal valid run
 * goes through utf8proc, and each byte that does not start a valid sequence
 * is kept as it is. utf8proc refuses the whole string at the first such
 * byte, and returning "" for it made every invalid string fold to the same
 * empty result: equals_ignore_case called any two of them equal, and
 * casefold("ABC\xff") lost the "ABC". Valid input takes the single
 * utf8proc_map call it always did. Out of memory still yields "". */
static void* map_to_string(const char* input, unsigned int options) {
    if (!input) return string_new_with_length("", 0);
    utf8proc_ssize_t inlen = (utf8proc_ssize_t)strlen(input);
    utf8proc_uint8_t* out = NULL;
    utf8proc_ssize_t n = utf8proc_map((const utf8proc_uint8_t*)input, inlen,
                                      &out, options);
    if (n >= 0 && out) {
        void* s = string_new_with_length((const char*)out, (size_t)n);
        free(out);
        return s;
    }
    if (out) free(out);
    if (n != UTF8PROC_ERROR_INVALIDUTF8) return string_new_with_length("", 0);

    map_buf b = { NULL, 0, 0 };
    utf8proc_ssize_t pos = 0;
    int ok = 1;
    while (ok && pos < inlen) {
        utf8proc_ssize_t run = pos;
        while (pos < inlen) {
            utf8proc_int32_t cp;
            utf8proc_ssize_t adv = utf8proc_iterate(
                (const utf8proc_uint8_t*)(input + pos), inlen - pos, &cp);
            if (adv <= 0 || cp < 0) break;
            pos += adv;
        }
        if (pos > run) {
            utf8proc_uint8_t* seg = NULL;
            utf8proc_ssize_t m = utf8proc_map((const utf8proc_uint8_t*)(input + run),
                                              pos - run, &seg, options);
            ok = m >= 0 && seg && map_buf_put(&b, seg, (size_t)m);
            if (seg) free(seg);
        }
        if (ok && pos < inlen) {
            ok = map_buf_put(&b, input + pos, 1);   /* the invalid byte, as is */
            pos++;
        }
    }
    void* s = ok ? string_new_with_length(b.p ? b.p : "", b.n)
                 : string_new_with_length("", 0);
    free(b.p);
    return s;
}

/* NFC / NFD normalization. STABLE keeps the result stable across utf8proc
 * versions for the same Unicode data. */
void* aether_unicode_nfc(const char* input) {
    return map_to_string(input,
        UTF8PROC_COMPOSE | UTF8PROC_STABLE);
}
void* aether_unicode_nfd(const char* input) {
    return map_to_string(input,
        UTF8PROC_DECOMPOSE | UTF8PROC_STABLE);
}

/* Accent folding: decompose, then strip the combining marks. "café" -> "cafe".
 * STRIPMARK requires DECOMPOSE (utf8proc's contract), and DECOMPOSE and COMPOSE
 * are mutually exclusive in one utf8proc_map call, so the result is left in
 * decomposed form. Once the marks are gone there is nothing to recompose for
 * the Latin text this targets (a base letter with no mark composes to itself),
 * so the output is the accent-free string either way. */
void* aether_unicode_fold_accents(const char* input) {
    return map_to_string(input,
        UTF8PROC_DECOMPOSE | UTF8PROC_STRIPMARK | UTF8PROC_STABLE);
}

/* Case folding for case-insensitive comparison. Not the same as lowercasing:
 * casefolding maps e.g. 'ß' -> "ss" and is designed for caseless matching.
 * NFC-composed after folding so equal strings fold to byte-identical results. */
void* aether_unicode_casefold(const char* input) {
    return map_to_string(input,
        UTF8PROC_CASEFOLD | UTF8PROC_COMPOSE | UTF8PROC_STABLE);
}

/* The uppercase mappings that are more than one code point: the unconditional
 * entries of Unicode 18's SpecialCasing.txt, which utf8proc does not carry (its
 * utf8proc_toupper makes 'ß' the one letter 'ẞ'). Sorted by code point. The
 * file's conditional entries change no uppercase but the Turkish and
 * Azerbaijani 'i', which `upper` leaves out. Regenerate when utf8proc moves to
 * a newer Unicode. */
typedef struct { utf8proc_int32_t cp; uint16_t to[3]; } special_upper;
static const special_upper SPECIAL_UPPER[] = {
    {0x00DF, {0x0053, 0x0053, 0}}, {0x0149, {0x02BC, 0x004E, 0}},
    {0x01F0, {0x004A, 0x030C, 0}}, {0x0390, {0x0399, 0x0308, 0x0301}},
    {0x03B0, {0x03A5, 0x0308, 0x0301}}, {0x0587, {0x0535, 0x0552, 0}},
    {0x1E96, {0x0048, 0x0331, 0}}, {0x1E97, {0x0054, 0x0308, 0}},
    {0x1E98, {0x0057, 0x030A, 0}}, {0x1E99, {0x0059, 0x030A, 0}},
    {0x1E9A, {0x0041, 0x02BE, 0}}, {0x1F50, {0x03A5, 0x0313, 0}},
    {0x1F52, {0x03A5, 0x0313, 0x0300}}, {0x1F54, {0x03A5, 0x0313, 0x0301}},
    {0x1F56, {0x03A5, 0x0313, 0x0342}}, {0x1F80, {0x1F08, 0x0399, 0}},
    {0x1F81, {0x1F09, 0x0399, 0}}, {0x1F82, {0x1F0A, 0x0399, 0}},
    {0x1F83, {0x1F0B, 0x0399, 0}}, {0x1F84, {0x1F0C, 0x0399, 0}},
    {0x1F85, {0x1F0D, 0x0399, 0}}, {0x1F86, {0x1F0E, 0x0399, 0}},
    {0x1F87, {0x1F0F, 0x0399, 0}}, {0x1F88, {0x1F08, 0x0399, 0}},
    {0x1F89, {0x1F09, 0x0399, 0}}, {0x1F8A, {0x1F0A, 0x0399, 0}},
    {0x1F8B, {0x1F0B, 0x0399, 0}}, {0x1F8C, {0x1F0C, 0x0399, 0}},
    {0x1F8D, {0x1F0D, 0x0399, 0}}, {0x1F8E, {0x1F0E, 0x0399, 0}},
    {0x1F8F, {0x1F0F, 0x0399, 0}}, {0x1F90, {0x1F28, 0x0399, 0}},
    {0x1F91, {0x1F29, 0x0399, 0}}, {0x1F92, {0x1F2A, 0x0399, 0}},
    {0x1F93, {0x1F2B, 0x0399, 0}}, {0x1F94, {0x1F2C, 0x0399, 0}},
    {0x1F95, {0x1F2D, 0x0399, 0}}, {0x1F96, {0x1F2E, 0x0399, 0}},
    {0x1F97, {0x1F2F, 0x0399, 0}}, {0x1F98, {0x1F28, 0x0399, 0}},
    {0x1F99, {0x1F29, 0x0399, 0}}, {0x1F9A, {0x1F2A, 0x0399, 0}},
    {0x1F9B, {0x1F2B, 0x0399, 0}}, {0x1F9C, {0x1F2C, 0x0399, 0}},
    {0x1F9D, {0x1F2D, 0x0399, 0}}, {0x1F9E, {0x1F2E, 0x0399, 0}},
    {0x1F9F, {0x1F2F, 0x0399, 0}}, {0x1FA0, {0x1F68, 0x0399, 0}},
    {0x1FA1, {0x1F69, 0x0399, 0}}, {0x1FA2, {0x1F6A, 0x0399, 0}},
    {0x1FA3, {0x1F6B, 0x0399, 0}}, {0x1FA4, {0x1F6C, 0x0399, 0}},
    {0x1FA5, {0x1F6D, 0x0399, 0}}, {0x1FA6, {0x1F6E, 0x0399, 0}},
    {0x1FA7, {0x1F6F, 0x0399, 0}}, {0x1FA8, {0x1F68, 0x0399, 0}},
    {0x1FA9, {0x1F69, 0x0399, 0}}, {0x1FAA, {0x1F6A, 0x0399, 0}},
    {0x1FAB, {0x1F6B, 0x0399, 0}}, {0x1FAC, {0x1F6C, 0x0399, 0}},
    {0x1FAD, {0x1F6D, 0x0399, 0}}, {0x1FAE, {0x1F6E, 0x0399, 0}},
    {0x1FAF, {0x1F6F, 0x0399, 0}}, {0x1FB2, {0x1FBA, 0x0399, 0}},
    {0x1FB3, {0x0391, 0x0399, 0}}, {0x1FB4, {0x0386, 0x0399, 0}},
    {0x1FB6, {0x0391, 0x0342, 0}}, {0x1FB7, {0x0391, 0x0342, 0x0399}},
    {0x1FBC, {0x0391, 0x0399, 0}}, {0x1FC2, {0x1FCA, 0x0399, 0}},
    {0x1FC3, {0x0397, 0x0399, 0}}, {0x1FC4, {0x0389, 0x0399, 0}},
    {0x1FC6, {0x0397, 0x0342, 0}}, {0x1FC7, {0x0397, 0x0342, 0x0399}},
    {0x1FCC, {0x0397, 0x0399, 0}}, {0x1FD2, {0x0399, 0x0308, 0x0300}},
    {0x1FD3, {0x0399, 0x0308, 0x0301}}, {0x1FD6, {0x0399, 0x0342, 0}},
    {0x1FD7, {0x0399, 0x0308, 0x0342}}, {0x1FE2, {0x03A5, 0x0308, 0x0300}},
    {0x1FE3, {0x03A5, 0x0308, 0x0301}}, {0x1FE4, {0x03A1, 0x0313, 0}},
    {0x1FE6, {0x03A5, 0x0342, 0}}, {0x1FE7, {0x03A5, 0x0308, 0x0342}},
    {0x1FF2, {0x1FFA, 0x0399, 0}}, {0x1FF3, {0x03A9, 0x0399, 0}},
    {0x1FF4, {0x038F, 0x0399, 0}}, {0x1FF6, {0x03A9, 0x0342, 0}},
    {0x1FF7, {0x03A9, 0x0342, 0x0399}}, {0x1FFC, {0x03A9, 0x0399, 0}},
    {0xFB00, {0x0046, 0x0046, 0}}, {0xFB01, {0x0046, 0x0049, 0}},
    {0xFB02, {0x0046, 0x004C, 0}}, {0xFB03, {0x0046, 0x0046, 0x0049}},
    {0xFB04, {0x0046, 0x0046, 0x004C}}, {0xFB05, {0x0053, 0x0054, 0}},
    {0xFB06, {0x0053, 0x0054, 0}}, {0xFB13, {0x0544, 0x0546, 0}},
    {0xFB14, {0x0544, 0x0535, 0}}, {0xFB15, {0x0544, 0x053B, 0}},
    {0xFB16, {0x054E, 0x0546, 0}}, {0xFB17, {0x0544, 0x053D, 0}},
    {0x1DF95, {0x0053, 0x0053, 0}},
};

/* Each code point of `input` through `map`, which writes the code points it
 * becomes to `out` (room for three) and returns how many. A byte that does
 * not start a valid sequence is kept as it is, as map_to_string keeps one. */
static void* map_code_points(const char* input,
                             int (*map)(utf8proc_int32_t cp, utf8proc_int32_t* out)) {
    if (!input) return string_new_with_length("", 0);
    utf8proc_ssize_t len = (utf8proc_ssize_t)strlen(input);
    map_buf b = { NULL, 0, 0 };
    utf8proc_ssize_t pos = 0;
    int ok = 1;
    while (ok && pos < len) {
        utf8proc_int32_t cp;
        utf8proc_ssize_t adv = utf8proc_iterate(
            (const utf8proc_uint8_t*)(input + pos), len - pos, &cp);
        if (adv <= 0 || cp < 0) {
            ok = map_buf_put(&b, input + pos, 1);   /* the invalid byte, as is */
            pos++;
            continue;
        }
        utf8proc_int32_t to[3];
        int count = map(cp, to);
        for (int i = 0; ok && i < count; i++) {
            utf8proc_uint8_t enc[4];
            utf8proc_ssize_t m = utf8proc_encode_char(to[i], enc);
            ok = m > 0 && map_buf_put(&b, enc, (size_t)m);
        }
        pos += adv;
    }
    void* s = ok ? string_new_with_length(b.p ? b.p : "", b.n)
                 : string_new_with_length("", 0);
    free(b.p);
    return s;
}

static int lower_code_point(utf8proc_int32_t cp, utf8proc_int32_t* out) {
    out[0] = utf8proc_tolower(cp);
    return 1;
}

static int upper_code_point(utf8proc_int32_t cp, utf8proc_int32_t* out) {
    size_t lo = 0, hi = sizeof SPECIAL_UPPER / sizeof SPECIAL_UPPER[0];
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (SPECIAL_UPPER[mid].cp < cp) lo = mid + 1;
        else hi = mid;
    }
    if (lo < sizeof SPECIAL_UPPER / sizeof SPECIAL_UPPER[0] && SPECIAL_UPPER[lo].cp == cp) {
        int n = 0;
        while (n < 3 && SPECIAL_UPPER[lo].to[n]) { out[n] = SPECIAL_UPPER[lo].to[n]; n++; }
        return n;
    }
    out[0] = utf8proc_toupper(cp);
    return 1;
}

/* Lowercasing by Unicode's simple lowercase mapping, one code point at a time
 * (utf8proc_tolower): the field of UnicodeData.txt, nothing from
 * SpecialCasing.txt. So there is no context (a word-final 'Σ' becomes 'σ', not
 * 'ς'), no locale (Turkish 'I' is 'i'), and no mapping to more than one code
 * point ('İ', U+0130, becomes plain 'i'). Each code point maps to one, so the
 * result is not renormalized: lowering can leave text that NFC would compose
 * ('T' + U+0308 lowers to 't' + U+0308, which NFC makes 'ẗ'), and a caller who
 * compares should normalize afterwards. */
void* aether_unicode_lower(const char* input) {
    return map_code_points(input, lower_code_point);
}

/* Uppercasing by Unicode's full mapping: the simple one of each code point
 * (utf8proc_toupper), or the two or three code points SpecialCasing.txt gives
 * it ('ß' -> "SS", 'ﬁ' -> "FI"). No locale, so Turkish 'i' is 'I', and no
 * renormalizing, as for lower. */
void* aether_unicode_upper(const char* input) {
    return map_code_points(input, upper_code_point);
}

/* A grapheme break before `cp`, given the codepoint before it.
 * utf8proc_grapheme_break_stateful with GB9c (UAX #29: no break in
 * Consonant [Extend Linker]* Linker [Extend Linker]* x Consonant) put right:
 * the vendored utf8proc keeps no break after any Linker, whatever began the
 * run, so "1" + U+09CD + U+0995 came out as one cluster instead of two.
 * `conj` says whether the run of Extend and Linker codepoints since the last
 * other one began at a Consonant; start it at 0. */
static int grapheme_break_at(utf8proc_int32_t prev, utf8proc_int32_t cp,
                             utf8proc_int32_t* state, int* conj) {
    int brk = utf8proc_grapheme_break_stateful(prev, cp, state);
    int icb = utf8proc_get_property(cp)->indic_conjunct_break;
    if (!brk && icb == UTF8PROC_INDIC_CONJUNCT_BREAK_CONSONANT && !*conj)
        brk = utf8proc_grapheme_break(prev, cp); /* the rules without GB9c */
    if (icb == UTF8PROC_INDIC_CONJUNCT_BREAK_CONSONANT) *conj = 1;
    else if (icb != UTF8PROC_INDIC_CONJUNCT_BREAK_EXTEND &&
             icb != UTF8PROC_INDIC_CONJUNCT_BREAK_LINKER) *conj = 0;
    return brk;
}

/* The number of grapheme clusters (user-perceived characters) in `input`.
 * Decodes codepoints with utf8proc_iterate and counts a boundary before each
 * codepoint per grapheme_break_at. A malformed byte ends the
 * scan (returns the count so far) rather than looping. */
int aether_unicode_grapheme_len(const char* input) {
    if (!input) return 0;
    utf8proc_ssize_t len = (utf8proc_ssize_t)strlen(input);
    utf8proc_ssize_t pos = 0;
    utf8proc_int32_t prev = 0;
    utf8proc_int32_t state = 0;
    int count = 0;
    int have_prev = 0;
    int conj = 0;
    while (pos < len) {
        utf8proc_int32_t cp;
        utf8proc_ssize_t adv = utf8proc_iterate(
            (const utf8proc_uint8_t*)(input + pos), len - pos, &cp);
        if (adv <= 0 || cp < 0) break; /* malformed: stop */
        if (!have_prev) {
            count = 1; /* the first codepoint opens the first cluster */
            have_prev = 1;
            conj = utf8proc_get_property(cp)->indic_conjunct_break ==
                   UTF8PROC_INDIC_CONJUNCT_BREAK_CONSONANT;
        } else if (grapheme_break_at(prev, cp, &state, &conj)) {
            count++;
        }
        prev = cp;
        pos += adv;
    }
    return count;
}

/* The substring of `input` spanning grapheme clusters [start, start+count),
 * as a managed AetherString. Grapheme-correct: it never splits a multi-byte
 * character or a combining sequence, unlike a byte-indexed slice. A start past
 * the end, or count <= 0, yields "". count < 0 is treated as "to the end".
 * As in grapheme_len, a malformed byte ends the scan: the span stops before
 * it (it used to run on to the end of the input, the bad byte included). */
void* aether_unicode_grapheme_substring(const char* input, int start, int count) {
    if (!input || start < 0) return string_new_with_length("", 0);
    utf8proc_ssize_t len = (utf8proc_ssize_t)strlen(input);
    utf8proc_ssize_t pos = 0;
    utf8proc_int32_t prev = 0;
    utf8proc_int32_t state = 0;
    int cluster = -1;             /* index of the cluster the cursor is in */
    int have_prev = 0;
    int conj = 0;
    utf8proc_ssize_t byte_start = -1; /* byte offset where cluster `start` begins */
    utf8proc_ssize_t byte_end = len;  /* byte offset where the span ends */
    int taken = 0;

    while (pos < len) {
        utf8proc_int32_t cp;
        utf8proc_ssize_t adv = utf8proc_iterate(
            (const utf8proc_uint8_t*)(input + pos), len - pos, &cp);
        if (adv <= 0 || cp < 0) { byte_end = pos; break; }
        int boundary = 1;
        if (!have_prev)
            conj = utf8proc_get_property(cp)->indic_conjunct_break ==
                   UTF8PROC_INDIC_CONJUNCT_BREAK_CONSONANT;
        else
            boundary = grapheme_break_at(prev, cp, &state, &conj);
        if (boundary) {
            cluster++;
            if (cluster == start) byte_start = pos;
            if (byte_start >= 0 && cluster >= start) {
                if (count >= 0 && taken >= count) { byte_end = pos; break; }
                taken++;
            }
        }
        prev = cp;
        have_prev = 1;
        pos += adv;
    }
    if (byte_start < 0) return string_new_with_length("", 0);
    return string_new_with_length(input + byte_start,
                                  (size_t)(byte_end - byte_start));
}
