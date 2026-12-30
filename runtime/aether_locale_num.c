// Aether — locale-independent float text conversion (see aether_locale_num.h)
//
// Three backends, chosen per-function because platform support is uneven:
//
//   1. _l-suffixed libc calls, locale as an explicit argument.
//        macOS/BSD: snprintf_l(buf, n, LOC, fmt, ...)   locale BEFORE fmt
//        Windows:   _strtod_l / _strtof_l, parse side only, under MSVC.
//                   mingw-w64 parses with its own correctly rounded
//                   parsers instead (aether_mingw_c_parse, #3818).
//
//   2. Thread-local locale bracket, where the parser takes a locale but the
//      formatter does not. Never disturbs other threads or the host.
//        glibc/musl: uselocale()
//        Windows:    _configthreadlocale() + setlocale(). The _l-suffixed
//                    printf family is msvcrt-only, and an object importing it
//                    cannot be linked by a UCRT toolchain (#1494).
//
//   3. Plain passthrough — for platforms with no locale machinery at all
//      (WASM/emcc, ARM newlib/-ffreestanding). This is NOT the post-hoc
//      "reformat afterwards" hack this file was written to delete: on those
//      targets LC_NUMERIC can never be anything but "C", so the plain call
//      is correct by construction. Same shape as AETHER_HAS_THREADS /
//      AETHER_HAS_FILESYSTEM degrading in aether_optimization_config.h.

#define _GNU_SOURCE  // glibc: strtod_l/strtof_l, uselocale, newlocale

#include "aether_locale_num.h"
#include "config/aether_optimization_config.h"  // AETHER_HAS_THREADS / _ATOMICS

#include <stdio.h>
#include <stdarg.h>  // va_list: the emit core takes a double or a long double
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <locale.h>
#include <math.h>    // NAN, HUGE_VAL, ldexp for the inf/nan and hex forms
#include <stdint.h>  // uint64_t for the hex significand

// ---------------------------------------------------------------------------
// Capability detection
// ---------------------------------------------------------------------------

#ifndef AETHER_HAS_LOCALE_CONV
#  if defined(__EMSCRIPTEN__) || defined(AETHER_NO_FILESYSTEM) || \
      defined(__NEWLIB__) || defined(_NEWLIB_VERSION)
     // Freestanding / WASM: no xlocale machinery, and LC_NUMERIC is pinned to
     // "C" anyway, so there is nothing to defend against.
#    define AETHER_HAS_LOCALE_CONV 0
#  else
#    define AETHER_HAS_LOCALE_CONV 1
#  endif
#endif

#if AETHER_HAS_LOCALE_CONV && defined(_WIN32)
#  define AETHER_LOCALE_WIN32 1
#else
#  define AETHER_LOCALE_WIN32 0
#endif

// Every mingw-w64 build parses with mingw-w64's own correctly rounded parsers
// (gdtoa, in libmingwex), whichever C runtime DLL it targets; MSVC, which does
// not define __MINGW32__, keeps the CRT's _strtof_l / _strtod_l.
//
// msvcrt (MSYS2's MINGW64, the msvcrt WinLibs): msvcrt.dll exports no
// _strtof_l. mingw-w64 12's import library has no __imp__strtof_l, so the
// call did not link (#3818), and mingw-w64 15's provides one that narrows
// _strtod_l, rounding twice. msvcrt.dll's own _strtod_l does not round
// correctly either ("9007199254740993.0000000001" gave 2^53, not 2^53 + 2).
//
// UCRT (MSYS2's UCRT64, the UCRT WinLibs, zig cc): Windows' ucrtbase.dll
// rounds correctly, but the program runs on whatever ucrtbase it finds, and
// Wine's narrows a double, as mingw-w64 15's msvcrt one does: the halfway
// test read "1.00000005960464477540" as 1.0 there. A program's numbers do not
// depend on the DLL it meets when the parser is linked into it.
#if AETHER_LOCALE_WIN32 && defined(__MINGW32__)
#  define AETHER_LOCALE_MINGW 1
#else
#  define AETHER_LOCALE_MINGW 0
#endif

// macOS and FreeBSD/DragonFly expose snprintf_l and friends via <xlocale.h>.
// NetBSD declares the same functions in <stdio.h>/<stdlib.h> and has no
// <xlocale.h>. OpenBSD has newlocale/uselocale but no _l-suffixed printf or
// strtod at all, so it takes the uselocale bracket on both sides.
#if AETHER_HAS_LOCALE_CONV && !AETHER_LOCALE_WIN32
#  if defined(__APPLE__) || defined(__FreeBSD__) || defined(__DragonFly__)
#    include <xlocale.h>
#    define AETHER_HAS_SNPRINTF_L 1
#  elif defined(__NetBSD__)
#    define AETHER_HAS_SNPRINTF_L 1
#  else
#    define AETHER_HAS_SNPRINTF_L 0
#  endif
#else
#  define AETHER_HAS_SNPRINTF_L 0
#endif

#if AETHER_HAS_LOCALE_CONV && !AETHER_LOCALE_WIN32 && !defined(__OpenBSD__)
#  define AETHER_HAS_STRTOD_L 1
#else
#  define AETHER_HAS_STRTOD_L 0
#endif

// ---------------------------------------------------------------------------
// The cached "C" locale handle
// ---------------------------------------------------------------------------
// Created once per process, never per call: string.from_double sits on hot
// paths (JSON serialisation, string interpolation) and newlocale is a heap
// allocation plus a category walk.
//
// Deliberately never freed. It is a single process-lifetime handle, the exact
// shape leak checkers treat as still-reachable rather than lost, and an atexit
// hook would introduce a destruction-order hazard against threads still
// formatting during shutdown.
//
// mingw-w64 needs none: its parsers take no locale handle.

#if AETHER_HAS_LOCALE_CONV && !AETHER_LOCALE_MINGW

#if AETHER_LOCALE_WIN32

typedef _locale_t aether_loc_t;
#define AETHER_LOC_NULL ((_locale_t)0)

static aether_loc_t aether_make_c_locale(void) {
    return _create_locale(LC_ALL, "C");
}

#else  // POSIX

typedef locale_t aether_loc_t;
#define AETHER_LOC_NULL ((locale_t)0)

static aether_loc_t aether_make_c_locale(void) {
    return newlocale(LC_ALL_MASK, "C", (locale_t)0);
}

#endif

// Lazy init WITHOUT pthread_once: aether_thread.h maps pthreads onto Win32 but
// deliberately does not provide pthread_once/PTHREAD_ONCE_INIT, so relying on
// it here fails to compile on MinGW (caught on winbaz, not in review).
//
// A benign race is acceptable here and cheaper than a mutex on this hot path:
// if two threads arrive together both may build a "C" locale and one handle is
// dropped. That is at most one small allocation lost once per process; it never
// corrupts state, because each handle is independently valid and immutable, and
// whatever is published is always a usable locale. Acquire/release ordering
// makes the publication well-defined rather than a data race on a plain
// pointer.

#if AETHER_HAS_ATOMICS && AETHER_HAS_THREADS
#include <stdatomic.h>
static _Atomic(aether_loc_t) g_c_locale = AETHER_LOC_NULL;

static aether_loc_t aether_c_locale(void) {
    aether_loc_t loc = atomic_load_explicit(&g_c_locale, memory_order_acquire);
    if (!loc) {
        loc = aether_make_c_locale();
        if (loc) atomic_store_explicit(&g_c_locale, loc, memory_order_release);
    }
    return loc;
}

#else  // no atomics, or a single-threaded build: a plain guard is sufficient

static aether_loc_t g_c_locale = AETHER_LOC_NULL;

static aether_loc_t aether_c_locale(void) {
    if (!g_c_locale) g_c_locale = aether_make_c_locale();
    return g_c_locale;
}

#endif

#endif  // AETHER_HAS_LOCALE_CONV && !AETHER_LOCALE_MINGW

// ---------------------------------------------------------------------------
// Emit
// ---------------------------------------------------------------------------

#if AETHER_LOCALE_WIN32
// Rewrite a msvcrt three-digit exponent to the C99 minimum-two-digit form,
// in place: "1e+010" -> "1e+10", "1e-005" -> "1e-05", "1e+300" unchanged.
// C99 says the exponent has "at least two digits", so only zeros beyond the
// second-from-last position are redundant. Returns the new length.
static int aether_fix_exponent(char* buf, size_t len) {
    char* e = NULL;
    for (size_t i = 0; i < len; i++) {
        if (buf[i] == 'e' || buf[i] == 'E') { e = buf + i; break; }
    }
    if (!e) return (int)len;

    char* digits = e + 1;
    if (*digits == '+' || *digits == '-') digits++;

    size_t ndigits = 0;
    while (digits[ndigits] >= '0' && digits[ndigits] <= '9') ndigits++;

    // Drop leading zeros, but never below two digits.
    size_t strip = 0;
    while (strip < ndigits && digits[strip] == '0' && (ndigits - strip) > 2) strip++;
    if (strip == 0) return (int)len;

    memmove(digits, digits + strip, len - (size_t)(digits - buf) - strip + 1);
    return (int)(len - strip);
}

// Replace the ambient radix in a formatted number with '.', in place. The
// radix is the only locale-dependent element of a %f/%e/%g conversion (no
// ' flag is ever passed), and it occurs at most once, so this is exact:
// the digits, sign, exponent and inf/nan spellings are locale-free. A
// multi-byte radix (some code pages) shrinks the text; the NUL moves with
// it. Returns the new length.
static int aether_replace_radix(char* buf, size_t len, const char* radix) {
    if (!radix || !radix[0] || (radix[0] == '.' && radix[1] == '\0')) return (int)len;
    size_t rl = strlen(radix);
    char* at = strstr(buf, radix);
    if (!at) return (int)len;
    at[0] = '.';
    if (rl > 1) {
        memmove(at + 1, at + rl, len - (size_t)(at - buf) - rl + 1);
        len -= rl - 1;
    }
    return (int)len;
}

// Every path must leave the thread's locale as it found it, including the two
// that decline to switch. `ap` carries the one value, a double or a long
// double, and is read by exactly one vsnprintf on every path.
static int aether_win_snprintf_c_locale(char* buf, size_t n, const char* fmt, va_list ap) {
    int prev_mode = _configthreadlocale(_ENABLE_PER_THREAD_LOCALE);
    if (prev_mode == -1) {
        // No per-thread locale on this CRT (msvcrt, the MINGW64 build):
        // switching the process-global one is not an option (see the header),
        // and returning the ambient text is what printed "0,5" for 0.5 under a
        // comma-decimal locale for as long as the locale regression test was
        // unable to fail (#2132). Format with the ambient radix and put '.'
        // back — exact for these conversions, no locale touched.
        const struct lconv* lc = localeconv();
        const char* radix = lc ? lc->decimal_point : NULL;
        int written = vsnprintf(buf, n, fmt, ap);
        if (written < 0 || (size_t)written >= n) return written;
        return aether_replace_radix(buf, (size_t)written, radix);
    }

    char inline_name[128];
    char* saved = NULL;
    if (prev_mode != _DISABLE_PER_THREAD_LOCALE) {
        const char* cur = setlocale(LC_NUMERIC, NULL);
        size_t len = cur ? strlen(cur) : 0;
        // A truncated name would restore a DIFFERENT locale permanently.
        saved = (len < sizeof inline_name) ? inline_name : (char*)malloc(len + 1);
        if (!cur || !saved) {
            _configthreadlocale(prev_mode);
            return vsnprintf(buf, n, fmt, ap);
        }
        memcpy(saved, cur, len + 1);
    }

    setlocale(LC_NUMERIC, "C");
    int written = vsnprintf(buf, n, fmt, ap);

    if (saved) {
        setlocale(LC_NUMERIC, saved);
        if (saved != inline_name) free(saved);
        _configthreadlocale(prev_mode);
    } else {
        _configthreadlocale(_DISABLE_PER_THREAD_LOCALE);
    }
    return written;
}
#endif

// The one value in `ap`, a double or a long double, formatted with '.' for
// the radix. Every backend pins the locale around the call, not the value,
// so both types share this (#3525): `ap` is read by exactly one vsnprintf
// on every path.
static int aether_c_vsnprintf_float(char* buf, size_t n, const char* fmt, va_list ap) {
    if (!buf || n == 0 || !fmt) return -1;

#if !AETHER_HAS_LOCALE_CONV
    // Backend 3 — LC_NUMERIC is structurally "C" on this target.
    return vsnprintf(buf, n, fmt, ap);

#elif AETHER_LOCALE_WIN32
    // Backend 2 (Windows). The radix is the only locale-dependent element of
    // %f/%e/%g here (no ' flag is ever passed), so bracket only when it is
    // not '.'.
    {
        const struct lconv* lc = localeconv();
        const char* radix = lc ? lc->decimal_point : NULL;
        int written = (!radix || (radix[0] == '.' && radix[1] == '\0'))
                      ? vsnprintf(buf, n, fmt, ap)
                      : aether_win_snprintf_c_locale(buf, n, fmt, ap);

        if (written < 0) {
            buf[0] = '\0';
            return written;
        }
        if ((size_t)written >= n) {
            buf[n - 1] = '\0';
            return written;
        }
        // Legacy msvcrt emits "1e+010" where C99 requires "1e+10".
        return aether_fix_exponent(buf, (size_t)written);
    }

#elif AETHER_HAS_SNPRINTF_L
    // Backend 1 (BSD/macOS). Locale BEFORE the format here.
    {
        aether_loc_t loc = aether_c_locale();
        if (!loc) return vsnprintf(buf, n, fmt, ap);
        return vsnprintf_l(buf, n, loc, fmt, ap);
    }

#else
    // Backend 2 (glibc/musl). No snprintf_l, so swap the THREAD's locale for
    // the duration of the call. uselocale is thread-local: other threads and
    // the embedding host are unaffected.
    {
        aether_loc_t loc = aether_c_locale();
        if (!loc) return vsnprintf(buf, n, fmt, ap);

        int saved_errno = errno;
        locale_t previous = uselocale(loc);
        int written = vsnprintf(buf, n, fmt, ap);
        // ALWAYS restore, on every path. `previous` is LC_GLOBAL_LOCALE (not
        // NULL) for a thread that never called uselocale itself — the common
        // case — so a `!= NULL` guard here would be wrong in intent and would
        // strand that thread in the C locale for the rest of its life.
        // uselocale(LC_GLOBAL_LOCALE) correctly puts it back on the global one.
        uselocale(previous);
        errno = saved_errno;  // uselocale must not perturb the caller's errno
        return written;
    }
#endif
}

static int aether_c_snprintf_float(char* buf, size_t n, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int written = aether_c_vsnprintf_float(buf, n, fmt, ap);
    va_end(ap);
    return written;
}

// ---------------------------------------------------------------------------
// Digits (#3844)
// ---------------------------------------------------------------------------
// "%.<P>g" of a double without snprintf, for P up to 17, and "%.<F>f" for F up
// to 17 while the digits are no more than 17. The text is that of the
// correctly rounded value, or none is given and snprintf writes it.
//
// A finite double is m * 2^e, exactly. Its digits are the integer nearest to
// x * 10^k: for %g with k chosen so that this has P digits, for %f with k the
// digits after the point. 10^k is taken from two
// small tables, 10^(27j) to 128 bits and 5^r exactly, and their product cut to
// 128 bits again. Every cut rounds down, so the product with the 64 bits of m
// is at most FLOAT_SLACK of its last units too small. The nearest integer is
// then known unless the part after the point lies within that of one half.
// There, an exact tie included, nothing is claimed: libc decides, as it did.
// That is 1 in 2^60 or so of random doubles, and the ties of short ones such
// as 100000.5 at 6 digits.
//
// A compiler without a 128-bit integer (32-bit ARM, MSVC) leaves it all to
// snprintf.
#ifdef __SIZEOF_INT128__

__extension__ typedef unsigned __int128 aether_u128;

#define FLOAT_SLACK 8

// 10^(27 j) for j from -12 to 12: the first 128 bits, rounded down.
static const uint64_t g_pow_big[25][2] = {
    { 0xcf42894a5dce35eaULL, 0x52064cac828675b9ULL }, /* 1e-324 */
    { 0xa76c582338ed2621ULL, 0xaf2af2b80af6f24eULL }, /* 1e-297 */
    { 0x873e4f75e2224e68ULL, 0x5a7744a6e804a291ULL }, /* 1e-270 */
    { 0xda7f5bf590966848ULL, 0xaf39a475506a899eULL }, /* 1e-243 */
    { 0xb080392cc4349decULL, 0xbd8d794d96aacfb3ULL }, /* 1e-216 */
    { 0x8e938662882af53eULL, 0x547eb47b7282ee9cULL }, /* 1e-189 */
    { 0xe65829b3046b0afaULL, 0x0cb4a5a3112a5112ULL }, /* 1e-162 */
    { 0xba121a4650e4ddebULL, 0x92f34d62616ce413ULL }, /* 1e-135 */
    { 0x964e858c91ba2655ULL, 0x3a6a07f8d510f86fULL }, /* 1e-108 */
    { 0xf2d56790ab41c2a2ULL, 0xfae27299423fb9c3ULL }, /* 1e-81 */
    { 0xc428d05aa4751e4cULL, 0xaa97e14c3c26b886ULL }, /* 1e-54 */
    { 0x9e74d1b791e07e48ULL, 0x775ea264cf55347dULL }, /* 1e-27 */
    { 0x8000000000000000ULL, 0x0000000000000000ULL }, /* 1e0 */
    { 0xcecb8f27f4200f3aULL, 0x0000000000000000ULL }, /* 1e27 */
    { 0xa70c3c40a64e6c51ULL, 0x999090b65f67d924ULL }, /* 1e54 */
    { 0x86f0ac99b4e8dafdULL, 0x69a028bb3ded71a3ULL }, /* 1e81 */
    { 0xda01ee641a708de9ULL, 0xe80e6f4820cc9495ULL }, /* 1e108 */
    { 0xb01ae745b101e9e4ULL, 0x5ec05dcff72e7f8fULL }, /* 1e135 */
    { 0x8e41ade9fbebc27dULL, 0x14588f13be847307ULL }, /* 1e162 */
    { 0xe5d3ef282a242e81ULL, 0x8f1668c8a86da5faULL }, /* 1e189 */
    { 0xb9a74a0637ce2ee1ULL, 0x6d953e2bd7173692ULL }, /* 1e216 */
    { 0x95f83d0a1fb69cd9ULL, 0x4abdaf101564f98eULL }, /* 1e243 */
    { 0xf24a01a73cf2dccfULL, 0xbc633b39673c8cecULL }, /* 1e270 */
    { 0xc3b8358109e84f07ULL, 0x0a862f80ec4700c8ULL }, /* 1e297 */
    { 0x9e19db92b4e31ba9ULL, 0x6c07a2c26a8346d1ULL }, /* 1e324 */
};

// 5^r. 10^r has the same leading bits.
static const uint64_t g_pow_five[27] = {
    1ULL, 5ULL, 25ULL, 125ULL,
    625ULL, 3125ULL, 15625ULL, 78125ULL,
    390625ULL, 1953125ULL, 9765625ULL, 48828125ULL,
    244140625ULL, 1220703125ULL, 6103515625ULL, 30517578125ULL,
    152587890625ULL, 762939453125ULL, 3814697265625ULL, 19073486328125ULL,
    95367431640625ULL, 476837158203125ULL, 2384185791015625ULL, 11920928955078125ULL,
    59604644775390625ULL, 298023223876953125ULL, 1490116119384765625ULL,
};

// The first 128 bits of 10^k, at most 3 units too small. -324 <= k < 351.
static aether_u128 float_pow10(int k) {
    int j = (k + 324) / 27;
    int r = k + 324 - j * 27;
    aether_u128 g = ((aether_u128)g_pow_big[j][0] << 64) | g_pow_big[j][1];
    if (r == 0) return g;
    uint64_t f = g_pow_five[r];
    f <<= __builtin_clzll(f);
    aether_u128 lo = (aether_u128)f * (uint64_t)g;
    aether_u128 hi = (aether_u128)f * (uint64_t)(g >> 64) + (uint64_t)(lo >> 64);
    return (hi >> 127) ? hi : (hi << 1) | ((uint64_t)lo >> 63);
}

static const uint64_t g_pow_ten[18] = {
    1ULL, 10ULL, 100ULL, 1000ULL, 10000ULL, 100000ULL, 1000000ULL, 10000000ULL,
    100000000ULL, 1000000000ULL, 10000000000ULL, 100000000000ULL, 1000000000000ULL,
    10000000000000ULL, 100000000000000ULL, 1000000000000000ULL, 10000000000000000ULL,
    100000000000000000ULL
};

// The integer nearest to m * 2^(e2 - 63) * 10^k into *d. 1 when it is known,
// 0 when it is too close to call, -1 when it is `limit` or more before it is
// rounded. m has its top bit set, and limit is at most 10^17.
static int float_scaled(uint64_t m, int e2, int k, uint64_t limit, uint64_t* d) {
    int lg = (k * 217706) >> 16;                // 2^lg <= 10^k < 2^(lg+1)
    int sh = 126 - e2 - lg;
    // h below is from 2^126 to 2^128, and the value h / 2^sh.
    if (sh < 66) return -1;                     // 2^60 or more
    if (sh > 128) { *d = 0; return 1; }         // under a half
    if (sh > 126) return 0;                     // about a half: libc's
    aether_u128 g = float_pow10(k);
    aether_u128 lo = (aether_u128)m * (uint64_t)g;
    aether_u128 h = (aether_u128)m * (uint64_t)(g >> 64) + (uint64_t)(lo >> 64);
    *d = (uint64_t)(h >> sh);
    if (*d >= limit) return -1;
    aether_u128 half = (aether_u128)1 << (sh - 1);
    aether_u128 part = h & ((half << 1) - 1);
    if (part <= half && half - part <= FLOAT_SLACK) return 0;
    if (part > half) ++*d;
    return 1;
}

// `value`'s 53 bits at the top of 64, and e2 with 2^e2 <= |value| < 2^(e2+1).
// 0 for a zero, a subnormal, an infinity and a NaN: libc writes the last three.
static uint64_t float_parts(uint64_t bits, int* e2) {
    int be = (int)((bits >> 52) & 0x7FF);
    if (be == 0 || be == 0x7FF) return 0;
    *e2 = be - 1023;
    return (bits << 11) | (1ULL << 63);
}

// `value` as "%.<P>g" writes it, into `out` (at least 48 bytes); its length,
// or 0 when libc is to write it.
static int float_text_g(char* out, double value, int P) {
    uint64_t bits;
    memcpy(&bits, &value, sizeof bits);
    int e2;
    uint64_t m = float_parts(bits, &e2);
    if (value == 0.0) {
        memcpy(out, "-0", 3);
        if (!(bits >> 63)) memcpy(out, "0", 2);
        return 1 + (int)(bits >> 63);
    }
    if (!m) return 0;

    // The decimal exponent is this or one more: exact for every double.
    int e10 = (e2 * 315653) >> 20;
    uint64_t d;
    int known = float_scaled(m, e2, P - 1 - e10, g_pow_ten[P], &d);
    if (known < 0) known = float_scaled(m, e2, P - 1 - ++e10, g_pow_ten[P], &d);
    if (known <= 0) return 0;
    if (d == g_pow_ten[P]) { d = g_pow_ten[P - 1]; e10++; }

    // The digits, their trailing zeros dropped as %g drops them.
    char dig[20];
    int n = P;
    for (int i = P - 1; i >= 0; i--) { dig[i] = (char)('0' + (int)(d % 10)); d /= 10; }
    while (n > 1 && dig[n - 1] == '0') n--;

    char* o = out;
    if (bits >> 63) *o++ = '-';
    if (e10 < -4 || e10 >= P) {
        *o++ = dig[0];
        if (n > 1) { *o++ = '.'; memcpy(o, dig + 1, (size_t)(n - 1)); o += n - 1; }
        *o++ = 'e';
        int e = e10;
        if (e < 0) { *o++ = '-'; e = -e; } else *o++ = '+';
        if (e >= 100) { *o++ = (char)('0' + e / 100); e %= 100; }
        *o++ = (char)('0' + e / 10);
        *o++ = (char)('0' + e % 10);
    } else if (e10 < 0) {
        *o++ = '0'; *o++ = '.';
        for (int i = -1; i > e10; i--) *o++ = '0';
        memcpy(o, dig, (size_t)n); o += n;
    } else {
        for (int i = 0; i <= e10; i++) *o++ = i < n ? dig[i] : '0';
        if (n > e10 + 1) { *o++ = '.'; memcpy(o, dig + e10 + 1, (size_t)(n - e10 - 1)); o += n - e10 - 1; }
    }
    *o = '\0';
    return (int)(o - out);
}

// The same for "%.<F>f", with F from 0 to 17.
static int float_text_f(char* out, double value, int F) {
    uint64_t bits, d;
    memcpy(&bits, &value, sizeof bits);
    int e2;
    uint64_t m = float_parts(bits, &e2);
    if (value == 0.0) d = 0;
    else if (!m || float_scaled(m, e2, F, g_pow_ten[17], &d) <= 0) return 0;

    char dig[24];
    int n = 0;
    while (d || n <= F) { dig[n++] = (char)('0' + (int)(d % 10)); d /= 10; }
    char* o = out;
    if (bits >> 63) *o++ = '-';
    while (n > F) *o++ = dig[--n];
    if (F) { *o++ = '.'; while (n) *o++ = dig[--n]; }
    *o = '\0';
    return (int)(o - out);
}

// `value` as `fmt` writes it, when `fmt` is a plain "%g", "%f", or one of them
// with a precision of 1 to 17 (0 too for %f); else 0.
static int float_text(char* out, const char* fmt, double value) {
    if (fmt[0] != '%') return 0;
    const char* p = fmt + 1;
    int P = 6;
    if (*p == '.') {
        p++;
        if (*p < '0' || *p > '9') return 0;
        P = *p++ - '0';
        if (*p >= '0' && *p <= '9') P = P * 10 + (*p++ - '0');
    }
    if (!*p || p[1] || P > 17) return 0;
    if (*p == 'f') return float_text_f(out, value, P);
    return *p == 'g' && P > 0 ? float_text_g(out, value, P) : 0;
}

#endif  // __SIZEOF_INT128__

int aether_c_snprintf_double(char* buf, size_t n, const char* fmt, double value) {
#ifdef __SIZEOF_INT128__
    if (buf && n && fmt) {
        char text[48];
        int len = float_text(text, fmt, value);
        if (len > 0) {
            size_t copy = (size_t)len < n ? (size_t)len : n - 1;
            memcpy(buf, text, copy);
            buf[copy] = '\0';
            return len;
        }
    }
#endif
    return aether_c_snprintf_float(buf, n, fmt, value);
}

int aether_c_snprintf_long_double(char* buf, size_t n, const char* fmt, long double value) {
    return aether_c_snprintf_float(buf, n, fmt, value);
}

// ---------------------------------------------------------------------------
// Parse
// ---------------------------------------------------------------------------
// errno is deliberately NOT cleared here — callers set errno = 0 before the
// call and test for ERANGE after, exactly as they would around bare strtod.

// C99 strtod/strtof accept more than decimal text: "inf", "infinity", "nan"
// and "nan(n-char-seq)" in any case (#2472), and hexadecimal floating
// constants such as "0x1.8p3" (#2508), each after optional whitespace and
// sign. msvcrt's _strtod_l / _strtof_l (the MinGW default CRT) accept none
// of them: the "Infinity", "-Infinity" and "NaN" that string.from_double
// writes did not read back on Windows, and "0x1p3" read as 0 followed by
// garbage. These forms are read here, on every platform, before the platform
// parser sees the text, so every platform agrees by construction rather than
// by libc; only decimal text reaches the platform parser. A NaN's
// n-char-sequence is consumed and its payload ignored (the result is the
// default quiet NaN with the sign given).

// The C locale's isspace, spelled out because isspace itself follows the
// ambient LC_CTYPE.
static int aether_c_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}

static int aether_hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    // ASCII case fold: a letter OR 0x20 is its lower case.
    if ((c | 0x20) >= 'a' && (c | 0x20) <= 'f') return (c | 0x20) - 'a' + 10;
    return -1;
}

static int aether_bit_length(uint64_t v) {
    int n = 0;
    while (n < 64 && (v >> n) != 0) n++;
    return n;
}

// Read the hexadecimal constant at `p`, which starts "0x" or "0X", and round
// it to a binary format of `prec` significand bits (the leading one included)
// and normal exponents emin..emax: to nearest, ties to even, as a correctly
// rounded strtod does. The exact value is rounded straight to the format, so
// a float result is never double-rounded through double. Returns the
// magnitude as a double, which holds every value of both formats exactly,
// and sets *end past the constant. Without a hex digit after the prefix the
// constant is only the "0", the longest valid subject (C99 7.20.1.3), which
// is how strtod reads "0x" too.
//
// errno, following strtod: ERANGE with HUGE_VAL when the value overflows the
// format, and ERANGE when a nonzero value comes out inexact below the normal
// range (subnormal, or rounded to zero), which is glibc's underflow rule.
static double aether_hex_float(const char* p, int prec, int emin, int emax, const char** end) {
    const char* q = p + 2;
    uint64_t mant = 0;  // the leading significant digits, 61 to 64 bits once full
    int sticky = 0;     // a nonzero digit fell past what mant holds
    long long exp = 0;  // the value is (mant + a sticky fraction) * 2^exp
    int digits = 0;
    int d;
    // Leading zeros keep mant at 0 and so cost no capacity.
    for (; (d = aether_hex_digit(*q)) >= 0; q++, digits++) {
        if (mant >> 60) { sticky |= d != 0; exp += 4; }
        else mant = (mant << 4) | (uint64_t)d;
    }
    if (*q == '.') {
        const char* f = q + 1;
        for (; (d = aether_hex_digit(*f)) >= 0; f++, digits++) {
            if (mant >> 60) { sticky |= d != 0; }
            else { mant = (mant << 4) | (uint64_t)d; exp -= 4; }
        }
        if (digits) q = f;
    }
    if (!digits) {
        *end = p + 1;
        return 0.0;
    }
    if (*q == 'p' || *q == 'P') {
        const char* e = q + 1;
        int eneg = 0;
        if (*e == '+' || *e == '-') { eneg = *e == '-'; e++; }
        if (*e >= '0' && *e <= '9') {
            // Saturates: past a billion the result is 0 or inf whatever follows.
            long long ev = 0;
            for (; *e >= '0' && *e <= '9'; e++) {
                if (ev < 1000000000) ev = ev * 10 + (*e - '0');
            }
            exp += eneg ? -ev : ev;
            q = e;
        }
    }
    *end = q;
    if (mant == 0) return 0.0;

    int nbits = aether_bit_length(mant);
    long long lead = exp + nbits - 1;  // exponent of the leading bit
    if (lead > emax) {
        errno = ERANGE;
        return HUGE_VAL;
    }
    // Below half the least subnormal, 2^(emin - prec): rounds to zero.
    if (lead < (long long)emin - prec) {
        errno = ERANGE;
        return 0.0;
    }
    // Significand bits the result keeps: prec, fewer below the normal range,
    // down to 0 when the value lies in [half the least subnormal, the least
    // subnormal) and can only round to 0 or to it.
    int keep = prec;
    if (lead < emin) keep = prec - (int)(emin - lead);
    int shift = nbits - keep;  // at most 64, since keep >= 0
    uint64_t r;
    int inexact = sticky;
    if (shift <= 0) {
        r = mant << -shift;  // exact; sticky is 0 here, mant has under 61 bits
    } else {
        uint64_t rest = shift == 64 ? mant : mant & ((1ULL << shift) - 1);
        uint64_t half = 1ULL << (shift - 1);
        r = shift == 64 ? 0 : mant >> shift;
        inexact |= rest != 0;
        if (rest > half || (rest == half && (sticky || (r & 1)))) r++;
    }
    // The result is r * 2^scale; rounding up may have carried a bit.
    int scale = (int)(exp + shift);
    int top = scale + aether_bit_length(r) - 1;
    if (r != 0 && top > emax) {
        errno = ERANGE;
        return HUGE_VAL;
    }
    if (inexact && (r == 0 || top < emin)) errno = ERANGE;
    return ldexp((double)r, scale);  // exact: r * 2^scale is in the format
}

// The forms above, after the whitespace and sign strtod skips. Returns 1 with
// *value (signed) and *end set when `s` is one of them, 0 to leave `s` to the
// platform parser. `prec`, `emin`, `emax` give the target format, as for
// aether_hex_float.
static int aether_c_special(const char* s, int prec, int emin, int emax,
                            double* value, const char** end) {
    const char* p = s;
    while (aether_c_space(*p)) p++;
    int negative = 0;
    if (*p == '+' || *p == '-') {
        negative = *p == '-';
        p++;
    }
    double v;
    if (p[0] == '0' && (p[1] | 0x20) == 'x') {
        v = aether_hex_float(p, prec, emin, emax, end);
    } else if ((p[0] | 0x20) == 'i' && (p[1] | 0x20) == 'n' && (p[2] | 0x20) == 'f') {
        p += 3;
        if ((p[0] | 0x20) == 'i' && (p[1] | 0x20) == 'n' && (p[2] | 0x20) == 'i' &&
            (p[3] | 0x20) == 't' && (p[4] | 0x20) == 'y') {
            p += 5;
        }
        *end = p;
        v = HUGE_VAL;
    } else if ((p[0] | 0x20) == 'n' && (p[1] | 0x20) == 'a' && (p[2] | 0x20) == 'n') {
        p += 3;
        if (*p == '(') {
            const char* q = p + 1;
            while ((*q >= '0' && *q <= '9') || ((*q | 0x20) >= 'a' && (*q | 0x20) <= 'z') || *q == '_') q++;
            if (*q == ')') p = q + 1;
        }
        *end = p;
        v = (double)NAN;
    } else {
        return 0;
    }
    *value = negative ? -v : v;
    return 1;
}

#if AETHER_LOCALE_MINGW
// mingw-w64's own parsers (gdtoa, in libmingwex), correctly rounded to the
// result type. <stdlib.h> declares them unless __NO_ISOCEXT; they are
// declared here too so the call never depends on that.
float __cdecl __mingw_strtof(const char* __restrict__ s, char** __restrict__ end);
double __cdecl __mingw_strtod(const char* __restrict__ s, char** __restrict__ end);

// `single`: round to float (widened back exactly), else to double.
static double aether_mingw_parse(const char* text, char** end, int single) {
    return single ? (double)__mingw_strtof(text, end) : __mingw_strtod(text, end);
}

// Decimal text read as the C locale reads it, under mingw-w64 (#3818).
//
// mingw-w64's parser rounds correctly but reads the ambient radix
// (localeconv) and takes no locale argument, and msvcrt has no per-thread
// locale to bracket it with: _configthreadlocale refuses
// _ENABLE_PER_THREAD_LOCALE there (see aether_win_snprintf_c_locale). One
// way serves both C runtimes, so
// under a radix other than '.', the text a C-locale parse can read is copied
// with its '.' spelt as the ambient radix, the copy is parsed, and the end is
// mapped back to `s`. After aether_c_special has taken inf, nan and hex, that
// text is a sign, digits, one '.', and an exponent: the longest run of those
// characters with at most one '.' holds every byte the parse can take, and
// the ambient radix (',') lies outside it, so in the input it ends the parse
// as it does in the C locale. The digits reach the parser as they are, so the
// result is the correctly rounded one, the same bits as Windows' ucrtbase
// _strtof_l and _strtod_l.
//
// On msvcrt, like the formatter's msvcrt path, this reads the radix of the
// process global locale: a thread calling setlocale while another parses
// races with it, as it does with every msvcrt locale call. On UCRT,
// localeconv is the calling thread's locale when that thread enabled
// _ENABLE_PER_THREAD_LOCALE, the process's otherwise, and gdtoa reads the
// same one, so the copy and the parse agree on the radix either way.
static double aether_mingw_c_parse(const char* s, char** endptr, int single) {
    const char* p = s;
    while (aether_c_space(*p)) p++;

    const struct lconv* lc = localeconv();
    const char* radix = lc ? lc->decimal_point : NULL;
    char* end = NULL;
    if (!radix || !radix[0] || (radix[0] == '.' && radix[1] == '\0')) {
        double v = aether_mingw_parse(p, &end, single);
        if (endptr) *endptr = end == p ? (char*)s : end;
        return v;
    }

    const size_t no_dot = (size_t)-1;
    size_t n = 0;
    size_t dot = no_dot;
    for (;; n++) {
        char c = p[n];
        if (c == '.') {
            if (dot != no_dot) break;
            dot = n;
        } else if (!((c >= '0' && c <= '9') || c == '+' || c == '-' || c == 'e' || c == 'E')) {
            break;
        }
    }
    size_t rl = strlen(radix);
    size_t len = dot == no_dot ? n : n - 1 + rl;

    char inline_buf[128];
    char* buf = inline_buf;
    if (len >= sizeof inline_buf) {
        buf = (char*)malloc(len + 1);
        if (!buf) {
            if (endptr) *endptr = (char*)s;
            errno = ENOMEM;
            return 0.0;
        }
    }
    if (dot == no_dot) {
        memcpy(buf, p, n);
    } else {
        memcpy(buf, p, dot);
        memcpy(buf + dot, radix, rl);
        memcpy(buf + dot + rl, p + dot + 1, n - dot - 1);
    }
    buf[len] = '\0';

    double v = aether_mingw_parse(buf, &end, single);
    if (endptr) {
        size_t off = (size_t)(end - buf);
        // The parser takes the whole radix or none of it.
        if (dot != no_dot && off > dot) off -= rl - 1;
        *endptr = off == 0 ? (char*)s : (char*)(p + off);
    }
    if (buf != inline_buf) {
        int parse_errno = errno;
        free(buf);
        errno = parse_errno;
    }
    return v;
}
#endif

double aether_c_strtod(const char* s, char** endptr) {
    if (!s) {
        if (endptr) *endptr = NULL;
        return 0.0;
    }

    {
        double v;
        const char* end;
        if (aether_c_special(s, 53, -1022, 1023, &v, &end)) {  // binary64
            if (endptr) *endptr = (char*)end;
            return v;
        }
    }

#if !AETHER_HAS_LOCALE_CONV
    return strtod(s, endptr);

#elif AETHER_LOCALE_MINGW
    return aether_mingw_c_parse(s, endptr, 0);

#elif AETHER_LOCALE_WIN32
    {
        aether_loc_t loc = aether_c_locale();
        return loc ? _strtod_l(s, endptr, loc) : strtod(s, endptr);
    }

#elif AETHER_HAS_STRTOD_L
    // glibc, musl, macOS, FreeBSD and NetBSD provide strtod_l, so no
    // uselocale is needed on the parse side there.
    {
        aether_loc_t loc = aether_c_locale();
        return loc ? strtod_l(s, endptr, loc) : strtod(s, endptr);
    }
#else
    // OpenBSD: no strtod_l, so bracket the thread's locale as the format side
    // does.
    {
        aether_loc_t loc = aether_c_locale();
        if (!loc) return strtod(s, endptr);
        int saved_errno = errno;
        locale_t previous = uselocale(loc);
        errno = saved_errno;
        double v = strtod(s, endptr);
        int strtod_errno = errno;
        uselocale(previous);
        errno = strtod_errno;
        return v;
    }
#endif
}

float aether_c_strtof(const char* s, char** endptr) {
    if (!s) {
        if (endptr) *endptr = NULL;
        return 0.0f;
    }

    {
        double v;
        const char* end;
        // binary32: v is already rounded to float, so the narrowing is exact.
        if (aether_c_special(s, 24, -126, 127, &v, &end)) {
            if (endptr) *endptr = (char*)end;
            return (float)v;
        }
    }

#if !AETHER_HAS_LOCALE_CONV
    return strtof(s, endptr);

#elif AETHER_LOCALE_MINGW
    return (float)aether_mingw_c_parse(s, endptr, 1);  // exact: a float's bits

#elif AETHER_LOCALE_WIN32
    {
        aether_loc_t loc = aether_c_locale();
        return loc ? _strtof_l(s, endptr, loc) : strtof(s, endptr);
    }

#elif AETHER_HAS_STRTOD_L
    {
        aether_loc_t loc = aether_c_locale();
        return loc ? strtof_l(s, endptr, loc) : strtof(s, endptr);
    }
#else
    {
        aether_loc_t loc = aether_c_locale();
        if (!loc) return strtof(s, endptr);
        int saved_errno = errno;
        locale_t previous = uselocale(loc);
        errno = saved_errno;
        float v = strtof(s, endptr);
        int strtof_errno = errno;
        uselocale(previous);
        errno = strtof_errno;
        return v;
    }
#endif
}

// ---------------------------------------------------------------------------
// Test-only locale switch
// ---------------------------------------------------------------------------

int aether_test_setlocale(const char* name) {
    if (!name) return 0;
    // LC_ALL's numeric value is libc-specific (6 on glibc, 0 elsewhere), which
    // is exactly why this lives in C rather than being an `extern setlocale`
    // with a hardcoded constant on the Aether side.
    return setlocale(LC_ALL, name) != NULL ? 1 : 0;
}

int aether_test_decimal_point(void) {
    const struct lconv* lc = localeconv();
    if (!lc || !lc->decimal_point) return 0;
    return (unsigned char)lc->decimal_point[0];
}
