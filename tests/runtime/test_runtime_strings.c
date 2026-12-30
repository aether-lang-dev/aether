#include "test_harness.h"
#include "../../std/string/aether_string.h"
#include "../../runtime/aether_process_mem.h"
#include "../../runtime/aether_resource_caps.h"   /* aether_caps_malloc */
#include "../../runtime/actors/aether_panic.h"
#include "../../runtime/aether_locale_num.h"   /* #3828 */
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <math.h>

TEST_CATEGORY(string_concat_basic, TEST_CATEGORY_STDLIB) {
    AetherString* s1 = string_from_cstr("Hello");
    AetherString* s2 = string_from_cstr(" World");
    /* string_concat now returns a magic AetherString* (unified owned-heap
     * representation): compare via aether_string_data, free via string_release. */
    AetherString* result = string_concat(s1, s2);

    ASSERT_NOT_NULL(result);
    ASSERT_STREQ("Hello World", aether_string_data(result));

    string_free(s1);
    string_free(s2);
    string_release(result);
}

/* Sibling test for the wrapped variant added under #270. The wrapped
 * form is the only one whose result honours the stored length when
 * fed through `string.length()` — i.e., the only one that survives
 * embedded NULs. The bare-char* form stays for print / interpolation
 * paths. */
TEST_CATEGORY(string_concat_wrapped_binary_safe, TEST_CATEGORY_STDLIB) {
    /* Build a 5-byte payload with a NUL at offset 1. Using bare strcat
     * here would truncate at the NUL; the wrapped form must preserve
     * all five bytes. */
    AetherString* s1 = string_new_with_length("a\0b", 3);
    AetherString* s2 = string_new_with_length("c\0", 2);
    AetherString* result = string_concat_wrapped(s1, s2);

    ASSERT_NOT_NULL(result);
    ASSERT_EQ(5, (int)aether_string_length(result));
    ASSERT_EQ('a', aether_string_data(result)[0]);
    ASSERT_EQ('\0', aether_string_data(result)[1]);
    ASSERT_EQ('b', aether_string_data(result)[2]);
    ASSERT_EQ('c', aether_string_data(result)[3]);
    ASSERT_EQ('\0', aether_string_data(result)[4]);

    string_free(s1);
    string_free(s2);
    string_release(result);
}

TEST_CATEGORY(string_length, TEST_CATEGORY_STDLIB) {
    AetherString* s = string_from_cstr("Hello");
    ASSERT_EQ(5, string_length(s));
    string_free(s);
}

/* #3523: string_length returned (int) of a size_t, so a string over 2 GiB
 * read as a negative length and a loop over it quietly did nothing. It
 * panics instead. A header claiming 2 GiB and ten bytes is enough:
 * string_length reads the header, not the bytes. */
#if SIZE_MAX > INT_MAX && !defined(__wasi__)
static volatile int g_huge_length = 0;
TEST_CATEGORY(string_length_past_int_panics, TEST_CATEGORY_STDLIB) {
    static char bytes[1] = "";
    AetherString huge;
    memset(&huge, 0, sizeof huge);
    huge.magic = AETHER_STRING_MAGIC;
    huge.ref_count = AETHER_STRING_PINNED_REFS;
    huge.length = (size_t)INT_MAX + 10;
    huge.capacity = huge.length + 1;
    huge.data = bytes;

    char caught[96] = "";
    g_huge_length = 0;
    AetherJmpFrame* f = aether_try_push();
    if (AETHER_SIGSETJMP(f->buf, 1) == 0) {
        g_huge_length = string_length(&huge);
    }
    snprintf(caught, sizeof caught, "%s", f->reason ? f->reason : "");
    aether_try_pop();

    ASSERT_EQ(0, g_huge_length);
    ASSERT_STREQ("string: a length or position past 2 GiB does not fit an int", caught);
}

/* #3523: string_char_at compared the index with `(int)len` and
 * string_substring clamped `end` to `(int)slen`, both negative for a string
 * over 2 GiB, so every byte read as out of range and every substring came
 * back empty. The positions are the caller's ints and always fit; the
 * length is compared as a size_t. Only the first bytes are read, so the
 * header can claim the length over a short buffer. */
TEST_CATEGORY(string_positions_in_a_string_past_int, TEST_CATEGORY_STDLIB) {
    static char bytes[4] = "xyz";
    AetherString huge;
    memset(&huge, 0, sizeof huge);
    huge.magic = AETHER_STRING_MAGIC;
    huge.ref_count = AETHER_STRING_PINNED_REFS;
    huge.length = (size_t)INT_MAX + 10;
    huge.capacity = huge.length + 1;
    huge.data = bytes;

    ASSERT_EQ('x', string_char_at(&huge, 0));
    ASSERT_EQ('z', string_char_at(&huge, 2));
    AetherString* sub = string_substring(&huge, 0, 2);
    ASSERT_NOT_NULL(sub);
    ASSERT_EQ(2, (int)aether_string_length(sub));
    ASSERT_STREQ("xy", aether_string_data(sub));
    string_release(sub);
}
#endif

TEST_CATEGORY(string_char_at, TEST_CATEGORY_STDLIB) {
    AetherString* s = string_from_cstr("Hello");
    ASSERT_EQ('H', string_char_at(s, 0));
    ASSERT_EQ('e', string_char_at(s, 1));
    ASSERT_EQ('o', string_char_at(s, 4));

    /* Bytes >= 0x80 must come back as 0..255, not sign-extended. The function
     * used to return `char`, so 0x85 read as -123 and every binary parser
     * built on it broke on high bytes; WebSocket framing in contrib/tinyweb
     * was the casualty that surfaced it (#1516). */
    {
        const char raw[] = { (char)0x81, (char)0x85, (char)0xFF, 0x41, 0 };
        AetherString* hb = string_new_with_length(raw, 4);
        ASSERT_EQ(129, string_char_at(hb, 0));
        ASSERT_EQ(133, string_char_at(hb, 1));
        ASSERT_EQ(255, string_char_at(hb, 2));
        ASSERT_EQ(65,  string_char_at(hb, 3));
        ASSERT_EQ(129, string_char_at_n(hb, 4, 0));
        ASSERT_EQ(255, string_char_at_n(hb, 4, 2));
        string_release(hb);
    }
    string_free(s);
}

TEST_CATEGORY(string_index_of, TEST_CATEGORY_STDLIB) {
    AetherString* s = string_from_cstr("Hello World");
    ASSERT_EQ(6, string_index_of(s, "World"));
    ASSERT_EQ(-1, string_index_of(s, "xyz"));
    string_free(s);
}

TEST_CATEGORY(string_empty, TEST_CATEGORY_STDLIB) {
    AetherString* s = string_from_cstr("");
    ASSERT_EQ(0, string_length(s));
    string_free(s);
}

TEST_CATEGORY(string_reference_counting, TEST_CATEGORY_STDLIB) {
    AetherString* s1 = string_from_cstr("Test");
    ASSERT_EQ(1, s1->ref_count);

    // Simulate reference increment
    s1->ref_count++;
    ASSERT_EQ(2, s1->ref_count);

    // Free once (should decrement)
    s1->ref_count--;
    ASSERT_EQ(1, s1->ref_count);

    string_free(s1);
}

TEST_CATEGORY(string_concat_empty, TEST_CATEGORY_STDLIB) {
    AetherString* s1 = string_from_cstr("");
    AetherString* s2 = string_from_cstr("Hello");
    AetherString* result = string_concat(s1, s2);

    ASSERT_STREQ("Hello", aether_string_data(result));

    string_free(s1);
    string_free(s2);
    string_release(result);
}

TEST_CATEGORY(string_special_chars, TEST_CATEGORY_STDLIB) {
    AetherString* s = string_from_cstr("Hello\nWorld\t!");
    ASSERT_EQ(13, string_length(s));
    ASSERT_EQ('\n', string_char_at(s, 5));
    ASSERT_EQ('\t', string_char_at(s, 11));
    string_free(s);
}

TEST_CATEGORY(string_unicode_basic, TEST_CATEGORY_STDLIB) {
    // Basic unicode test (if supported)
    AetherString* s = string_from_cstr("Hello 世界");
    ASSERT_NOT_NULL(s);
    string_free(s);
}

TEST_CATEGORY(string_large, TEST_CATEGORY_STDLIB) {
    // Test with large string
    char large[1000];
    memset(large, 'A', 999);
    large[999] = '\0';

    AetherString* s = string_from_cstr(large);
    ASSERT_EQ(999, string_length(s));
    string_free(s);
}

/* Regression test: is_aether_string must NOT read past the end of a
 * short allocation. Pre-fix, a 4-byte magic read on a 1- or 2-byte
 * malloc tripped ASan even though the result was correct. The fix
 * short-circuits on the first non-magic byte (DE in little-endian),
 * which is the case for ~99.6% of arbitrary inputs. Validated with
 * `gcc -fsanitize=address` — see PR notes. Without instrumentation,
 * the previous code worked by accident: most allocators round small
 * mallocs up to a 16-byte block, so the OOB read landed in mapped
 * memory. Under ASan with byte-precise tracking, it aborted. */
TEST_CATEGORY(is_aether_string_short_alloc_safe, TEST_CATEGORY_STDLIB) {
    /* 1-byte allocation that doesn't start with 0xDE. */
    char* one = (char*)malloc(1);
    one[0] = 'x';
    ASSERT_EQ(0, is_aether_string(one));
    free(one);

    /* 2-byte allocation. */
    char* two = (char*)malloc(2);
    two[0] = 'h';
    two[1] = 'i';
    ASSERT_EQ(0, is_aether_string(two));
    free(two);

    /* NULL pointer must short-circuit before any read. */
    ASSERT_EQ(0, is_aether_string(NULL));

    /* A real AetherString must still be detected. */
    AetherString* s = string_from_cstr("hello");
    ASSERT_EQ(1, is_aether_string(s));
    string_free(s);
}

/* #1640: the contract is the sign, and only the sign. `return strcmp(...)`
 * satisfied it for adjacent characters and nothing else, so a caller writing
 * the documented `compare(a, b) == 1` was right about "b" vs "a" and wrong
 * about "c" vs "a". strcmp's magnitude is unspecified by C, so the old
 * behaviour was not even stable across libcs. */
TEST_CATEGORY(string_compare_sign_only, TEST_CATEGORY_STDLIB) {
    AetherString* a = string_from_cstr("a");
    AetherString* c = string_from_cstr("c");
    AetherString* z = string_from_cstr("z");

    ASSERT_EQ(1,  string_compare(c, a));
    ASSERT_EQ(-1, string_compare(a, c));
    ASSERT_EQ(1,  string_compare(z, a));
    ASSERT_EQ(-1, string_compare(a, z));
    ASSERT_EQ(0,  string_compare(a, a));

    /* A prefix sorts before the longer string it prefixes. */
    AetherString* ab  = string_from_cstr("ab");
    AetherString* abc = string_from_cstr("abc");
    ASSERT_EQ(-1, string_compare(ab, abc));
    ASSERT_EQ(1,  string_compare(abc, ab));

    /* Bytes order as unsigned, so a high byte sorts after ASCII rather than
     * before it (the same signedness trap string_char_at hit in #1516). */
    const char high[] = { (char)0x82, 0 };
    AetherString* hb = string_new_with_length(high, 1);
    ASSERT_EQ(1,  string_compare(hb, a));
    ASSERT_EQ(-1, string_compare(a, hb));

    string_free(a);
    string_free(c);
    string_free(z);
    string_free(ab);
    string_free(abc);
    string_release(hb);
}

/* Binary-safe: an AetherString carries its length, so bytes past an embedded
 * NUL take part. strcmp stopped at the NUL and called these two equal. */
TEST_CATEGORY(string_compare_embedded_nul, TEST_CATEGORY_STDLIB) {
    AetherString* ab = string_new_with_length("a\0b", 3);
    AetherString* ac = string_new_with_length("a\0c", 3);
    AetherString* a  = string_new_with_length("a\0", 2);

    ASSERT_EQ(-1, string_compare(ab, ac));
    ASSERT_EQ(1,  string_compare(ac, ab));
    ASSERT_EQ(0,  string_compare(ab, ab));
    ASSERT_EQ(-1, string_compare(a, ab));

    /* A null operand sorts first instead of reading as equal to everything,
     * so a missing string cannot silently satisfy an equality test. */
    ASSERT_EQ(-1, string_compare(NULL, ab));
    ASSERT_EQ(1,  string_compare(ab, NULL));
    ASSERT_EQ(0,  string_compare(NULL, NULL));

    string_release(ab);
    string_release(ac);
    string_release(a);
}

/* The interpolation formatter takes its arguments as varargs, as the
 * generated _aether_interp does. */
static size_t interp(char* out, size_t cap, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    size_t n = aether_interp_format(out, cap, NULL, fmt, ap);
    va_end(ap);
    return n;
}

/* #2521: a %s argument is written by its length, so a NUL in an
 * AetherString is a byte of the result; numbers go through snprintf as
 * written, whatever their length. */
TEST_CATEGORY(interp_format_by_length, TEST_CATEGORY_STDLIB) {
    AetherString* nul = string_new_with_length("x\0y", 3);
    char out[512];

    size_t n = interp(out, sizeof(out), "[%s]", nul);
    ASSERT_EQ(5, (int)n);
    ASSERT_TRUE(memcmp(out, "[x\0y]", 6) == 0);

    /* A plain char* to its NUL; NULL as the empty text (#3129); %%; a %c
     * of 0. */
    n = interp(out, sizeof(out), "%s|%s|100%%|%c.", "plain", (const char*)NULL, 0);
    ASSERT_EQ(14, (int)n);
    ASSERT_TRUE(memcmp(out, "plain||100%|\0.", 15) == 0);

    /* A conversion longer than the formatter's stack buffer is whole. */
    n = interp(out, sizeof(out), "%f", 1e300);
    ASSERT_EQ(308, (int)n);
    ASSERT_EQ(308, (int)strlen(out));

    /* Sizing pass, then a buffer too small: the full length either way,
     * the buffer filled as far as it goes and terminated. */
    ASSERT_EQ(9, (int)interp(NULL, 0, "%d-%lld", 1234, 5678LL));
    n = interp(out, 5, "%d-%lld", 1234, 5678LL);
    ASSERT_EQ(9, (int)n);
    ASSERT_STREQ("1234", out);

    /* Integers are written without snprintf; the extremes are exact. */
    interp(out, sizeof(out), "%d|%d|%lld|%llu|%u", INT_MIN, 0, LLONG_MIN, ULLONG_MAX, UINT_MAX);
    ASSERT_STREQ("-2147483648|0|-9223372036854775808|18446744073709551615|4294967295", out);

    string_release(nul);
}

/* string_release tells a one-block string (header, then payload) from a
 * two-block one by `data == s + 1`. string_new_with_length builds the one
 * block itself, and a payload adopted on its own never sits right after its
 * header, even where an allocator packs blocks of one size class side by
 * side (LeakSanitizer's, macOS malloc): there a 32-byte header and a 23-byte
 * payload were neighbours, the pair was freed as one block, and the payload
 * leaked on every release (#2549: std.spec's suite names under contrib's LSan). */
TEST_CATEGORY(string_layout_is_unambiguous, TEST_CATEGORY_STDLIB) {
    int64_t before = aether_heap_in_use();
    for (int i = 0; i < 256; i++) {
        AetherString* s = string_new_with_length("vulkan.vk: ray queries", 22);
        ASSERT_NOT_NULL(s);
        ASSERT_TRUE(s->data == (char*)(s + 1));
        ASSERT_EQ(22, (int)aether_string_length(s));
        AetherString* a = string_new_with_length("eleven char", 11);
        /* A 23-byte payload adopted on its own, as a file read's is.
         * string_concat used to make one; it writes one block now (#3530). */
        char* buf = (char*)aether_caps_malloc(23);
        ASSERT_NOT_NULL(buf);
        memcpy(buf, "eleven chareleven char", 23);
        AetherString* c = string_adopt_caps_buffer(buf, 22, 23);
        ASSERT_NOT_NULL(c);
        ASSERT_TRUE(c->data != (char*)(c + 1));
        ASSERT_STREQ("eleven chareleven char", aether_string_data(c));
        AetherString* j = string_concat(a, a);
        ASSERT_NOT_NULL(j);
        ASSERT_TRUE(j->data == (char*)(j + 1));
        ASSERT_EQ(22, (int)aether_string_length(j));
        ASSERT_STREQ("eleven chareleven char", aether_string_data(j));
        string_release(j);
        string_release(c);
        string_release(a);
        string_release(s);
    }
    if (aether_heap_in_use_exact()) ASSERT_TRUE(aether_heap_in_use() == before);
}

static void* interp_new(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    void* s = aether_interp_string(fmt, ap);
    va_end(ap);
    return s;
}

/* aether_interp_string formats a short result once, on the stack, and one
 * past its stack buffer a second time, sized; both carry every byte. */
TEST_CATEGORY(interp_string_short_and_long, TEST_CATEGORY_STDLIB) {
    void* s = interp_new("n=%d s=%s", 42, "ok");
    ASSERT_EQ(9, (int)aether_string_length(s));
    ASSERT_STREQ("n=42 s=ok", aether_string_data(s));
    string_release(s);

    char part[201];
    memset(part, 'x', 200);
    part[200] = '\0';
    AetherString* nul = string_new_with_length("a\0b", 3);
    void* l = interp_new("%s|%s|%d", part, nul, 7);
    ASSERT_EQ(200 + 1 + 3 + 1 + 1, (int)aether_string_length(l));
    const char* d = aether_string_data(l);
    ASSERT_TRUE(memcmp(d, part, 200) == 0);
    ASSERT_TRUE(memcmp(d + 200, "|a\0b|7", 7) == 0);
    string_release(l);
    string_release(nul);
}

/* #2919: a string other threads can reach is published, and its count then
 * changes atomically. Eight threads retain and release one published string
 * at once; with a plain count their increments and decrements are lost and
 * the count ends wrong (or the string is freed under them). */
#include "../../runtime/utils/aether_thread.h"

#define SHARED_THREADS 8
#define SHARED_ROUNDS 200000

static void* shared_count_churn(void* arg) {
    const void* s = arg;
    for (int i = 0; i < SHARED_ROUNDS; i++) string_retain(s);
    for (int i = 0; i < SHARED_ROUNDS; i++) string_release(s);
    return NULL;
}

TEST_CATEGORY(string_published_counts_atomically, TEST_CATEGORY_STDLIB) {
    AetherString* s = string_new("shared");
    aether_string_publish(s);
    ASSERT_TRUE((s->ref_count & AETHER_STRING_SHARED_BIT) != 0);
    ASSERT_EQ(1, s->ref_count & AETHER_STRING_COUNT_MASK);

    pthread_t t[SHARED_THREADS];
    for (int i = 0; i < SHARED_THREADS; i++)
        ASSERT_EQ(0, pthread_create(&t[i], NULL, shared_count_churn, s));
    for (int i = 0; i < SHARED_THREADS; i++) pthread_join(t[i], NULL);

    ASSERT_EQ(1, s->ref_count & AETHER_STRING_COUNT_MASK);
    ASSERT_STREQ("shared", aether_string_data(s));
    string_release(s);
}

/* A string not published keeps its plain count, and publishing leaves a
 * pinned string, a plain C string and NULL alone. */
TEST_CATEGORY(string_publish_only_marks_counted, TEST_CATEGORY_STDLIB) {
    AetherString* s = string_new("plain");
    string_retain(s);
    ASSERT_EQ(2, s->ref_count);
    string_release(s);
    ASSERT_EQ(1, s->ref_count);

    static char bytes[] = "pinned";
    AetherString pinned = { AETHER_STRING_MAGIC, AETHER_STRING_PINNED_REFS, 6, 7, bytes };
    aether_string_publish(&pinned);
    ASSERT_EQ(AETHER_STRING_PINNED_REFS, pinned.ref_count);
    string_retain(&pinned);
    string_release(&pinned);
    ASSERT_EQ(AETHER_STRING_PINNED_REFS, pinned.ref_count);

    aether_string_publish("c string");
    aether_string_publish(NULL);

    aether_string_publish(s);
    aether_string_publish(s);   /* a second publish changes nothing */
    ASSERT_EQ(AETHER_STRING_SHARED_BIT | 1, s->ref_count);
    string_release(s);
}

/* #3830: string.from_int and from_long write their digits without snprintf.
 * The text, its length and the string's shape are snprintf's "%d" / "%lld",
 * checked over every value near zero, both ends of each width, and each
 * power of ten and its neighbours. */
static int from_signed_matches(long long v, int as_int) {
    char want[32];
    if (as_int) snprintf(want, sizeof(want), "%d", (int)v);
    else snprintf(want, sizeof(want), "%lld", v);
    AetherString* s = as_int ? string_from_int((int)v) : string_from_long(v);
    int ok = s && is_aether_string(s) && s->length == strlen(want) &&
             s->data[s->length] == '\0' && memcmp(s->data, want, s->length) == 0;
    if (!ok) fprintf(stderr, "from_%s(%lld): got '%s', want '%s'\n",
                     as_int ? "int" : "long", v, s ? s->data : "(null)", want);
    if (s) string_release(s);
    return ok;
}

TEST_CATEGORY(string_from_int_and_long_match_snprintf, TEST_CATEGORY_STDLIB) {
    int bad = 0;
    for (long long v = -100000; v <= 100000; v++) {
        bad += !from_signed_matches(v, 1);
        bad += !from_signed_matches(v, 0);
    }
    const long long ends[] = { INT_MIN, INT_MIN + 1, INT_MAX - 1, INT_MAX,
                               LLONG_MIN, LLONG_MIN + 1, LLONG_MAX - 1, LLONG_MAX };
    for (size_t i = 0; i < sizeof(ends) / sizeof(ends[0]); i++) {
        if (ends[i] >= INT_MIN && ends[i] <= INT_MAX) bad += !from_signed_matches(ends[i], 1);
        bad += !from_signed_matches(ends[i], 0);
    }
    for (long long p = 10; p > 0 && p <= LLONG_MAX / 10; p *= 10) {
        for (long long d = -1; d <= 1; d++) {
            long long vs[] = { p + d, -(p + d) };
            for (int k = 0; k < 2; k++) {
                if (vs[k] >= INT_MIN && vs[k] <= INT_MAX) bad += !from_signed_matches(vs[k], 1);
                bad += !from_signed_matches(vs[k], 0);
            }
        }
    }
    ASSERT_EQ(0, bad);
}

/* #3828: an integral double below 1e6 is interpolated, and made by
 * string.from_float, as its digits without snprintf; below 1e15 the same
 * text stands in for %.15g (std.json). Checked against
 * aether_c_snprintf_double, the path every other value still takes, for
 * every integer near zero, both sides of each bound, both zeros, the
 * powers of two to 2^62, values with a fraction, NaN and the infinities. */
static int integral_text_matches(double x) {
    char want[64], got[64];
    int ok = 1;
    aether_c_snprintf_double(want, sizeof(want), "%g", x);
    void* s = interp_new("<%g>", x);
    char framed[80];
    snprintf(framed, sizeof(framed), "<%s>", want);
    if (!s || strcmp(aether_string_data(s), framed) != 0 ||
        aether_string_length(s) != strlen(framed)) ok = 0;
    if (s) string_release(s);
    AetherString* f = string_from_float(x);
    if (!f || strcmp(aether_string_data(f), want) != 0 || f->length != strlen(want)) ok = 0;
    if (f) string_release(f);
    /* The helper itself, at %.15g's bound: digits exactly where %.15g
     * writes digits, nothing elsewhere. */
    aether_c_snprintf_double(want, sizeof(want), "%.15g", x);
    int n = aether_integral_double_text(got, x, 1e15);
    int integral = isfinite(x) && fabs(x) < 1e15 && x == floor(x);
    if (integral ? (n <= 0 || strcmp(got, want) != 0 || (size_t)n != strlen(want)) : n != 0) ok = 0;
    if (!ok) fprintf(stderr, "integral double text of %.17g wrong\n", x);
    return ok;
}

TEST_CATEGORY(integral_double_text_matches_snprintf, TEST_CATEGORY_STDLIB) {
    int bad = 0;
    for (int i = -50000; i <= 50000; i++) bad += !integral_text_matches((double)i);
    for (int k = -3000; k <= 3000; k++) {
        bad += !integral_text_matches(1e6 + k);
        bad += !integral_text_matches(-1e6 - k);
        bad += !integral_text_matches(1e15 + k);
        bad += !integral_text_matches(-1e15 - k);
        bad += !integral_text_matches(k + 0.5);
    }
    for (int e = 0; e <= 62; e++) {
        bad += !integral_text_matches(ldexp(1.0, e));
        bad += !integral_text_matches(-ldexp(1.0, e));
        bad += !integral_text_matches(ldexp(1.0, e) - 1.0);
    }
    const double odd[] = { 0.0, -0.0, 0.25, -0.75, 999999.5, 1e-300, 1e300,
                           NAN, -NAN, INFINITY, -INFINITY, 4.5e15, 9.007199254740993e15 };
    for (size_t i = 0; i < sizeof(odd) / sizeof(odd[0]); i++) bad += !integral_text_matches(odd[i]);
    ASSERT_EQ(0, bad);
}

/* #3844: "%.<P>g" and "%.<F>f" of a double are written without snprintf. The same value as
 * a long double still goes to libc, so that is what it is held to: values
 * over the whole range, decimals as programs write them, and the neighbours
 * of the powers of two and ten. (A billion texts were compared so once, off
 * line; this is enough to notice a change.) */
static int float_text_matches(double x) {
    static const char* const f[] = { "%g", "%.9g", "%.15g", "%.16g", "%.17g", "%.1g",
                                     "%f", "%.2f", "%.0f", "%.10f", "%.17f" };
    static const char* const lf[] = { "%Lg", "%.9Lg", "%.15Lg", "%.16Lg", "%.17Lg", "%.1Lg",
                                      "%Lf", "%.2Lf", "%.0Lf", "%.10Lf", "%.17Lf" };
    for (int i = 0; i < 11; i++) {
        char got[400], want[400];
        int n = aether_c_snprintf_double(got, sizeof(got), f[i], x);
        int w = aether_c_snprintf_long_double(want, sizeof(want), lf[i], (long double)x);
        if (n != w || strcmp(got, want) != 0) {
            fprintf(stderr, "%s of %a: %s, libc %s\n", f[i], x, got, want);
            return 0;
        }
    }
    return 1;
}

TEST_CATEGORY(float_text_matches_libc, TEST_CATEGORY_STDLIB) {
    int bad = 0;
    unsigned long long r = 88172645463325252ULL;
    for (int i = 0; i < 15000 && bad < 10; i++) {
        r ^= r << 13; r ^= r >> 7; r ^= r << 17;
        double x;
        memcpy(&x, &r, sizeof x);
        if (isfinite(x)) bad += !float_text_matches(x);
        bad += !float_text_matches((double)(r % 1000000007ULL) / 1000.1);
        bad += !float_text_matches(-(double)(r % 1009ULL) * 0.37 - 0.013);
    }
    for (int e = -1070; e <= 1023; e++) {
        double x = ldexp(1.0, e);
        bad += !float_text_matches(nextafter(x, 0.0));
        bad += !float_text_matches(nextafter(x, INFINITY));
    }
    for (int e = -307; e <= 308; e++) {
        char t[16];
        snprintf(t, sizeof(t), "1e%d", e);
        double x = aether_c_strtod(t, NULL);
        bad += !float_text_matches(x);
        bad += !float_text_matches(nextafter(x, 0.0));
        bad += !float_text_matches(nextafter(x, INFINITY));
    }
    ASSERT_EQ(0, bad);
}

TEST_CATEGORY(float_text_forms, TEST_CATEGORY_STDLIB) {
    static const struct { const char* fmt; double x; const char* text; } t[] = {
        { "%g", 0.1, "0.1" }, { "%.17g", 0.1, "0.10000000000000001" },
        { "%g", -0.25, "-0.25" }, { "%g", 0.0001, "0.0001" }, { "%g", 0.00001, "1e-05" },
        { "%g", 999999.9, "1e+06" }, { "%g", 999999.4, "999999" }, { "%g", 9.9999996, "10" },
        { "%g", 1e100, "1e+100" }, { "%.17g", 1.7976931348623157e308, "1.7976931348623157e+308" },
        { "%.15g", 1234567890.125, "1234567890.125" }, { "%.17g", 1e22, "1e+22" },
        { "%.16g", 2.2250738585072014e-308, "2.225073858507201e-308" },
        { "%.1g", 0.95, "0.9" }, { "%.10g", 100.0, "100" }, { "%g", 0.0, "0" }, { "%.17g", -0.0, "-0" },
        { "%f", 1.5, "1.500000" }, { "%f", -0.0, "-0.000000" }, { "%f", 0.0000004, "0.000000" },
        { "%f", -0.0000005, "-0.000000" }, { "%f", 0.0000015, "0.000002" }, { "%.2f", 2.675, "2.67" },
        { "%.2f", 0.995, "0.99" }, { "%.2f", 99.999, "100.00" }, { "%.0f", 0.5, "0" },
        { "%.0f", 1.5, "2" }, { "%.0f", 2.5, "2" }, { "%.0f", 1e22, "10000000000000000000000" },
        { "%.17f", 0.1, "0.10000000000000001" }, { "%.1f", 1234567890.25, "1234567890.2" },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        char got[64];
        int n = aether_c_snprintf_double(got, sizeof(got), t[i].fmt, t[i].x);
        ASSERT_STREQ(t[i].text, got);
        ASSERT_EQ((int)strlen(t[i].text), n);
    }
    /* C99's snprintf: cut to what fits, and the whole length returned. */
    char small[4] = "xyz";
    ASSERT_EQ(5, aether_c_snprintf_double(small, sizeof(small), "%g", 0.125));
    ASSERT_STREQ("0.1", small);
    ASSERT_EQ(5, aether_c_snprintf_double(small, 1, "%g", 0.125));
    ASSERT_STREQ("", small);
}
