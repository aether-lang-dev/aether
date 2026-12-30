// Aether — locale-independent float text conversion
//
// MACHINE TEXT ONLY. Every conversion here behaves as if the process were in
// the "C" locale: the decimal separator is always '.', and digits are never
// grouped. Use these for wire formats, JSON, config files, string
// interpolation — anything that must be byte-identical on every machine
// regardless of the ambient locale.
//
// HUMAN-FACING formatting is the opposite requirement and belongs in
// std.number (issue #863 Phase 4), which takes an explicit locale argument.
// Do NOT route std.number through this header.
//
// Why this file exists: libc's snprintf/strtod/strtof obey LC_NUMERIC. A C
// program starts in the "C" locale, so a standalone Aether binary is safe by
// default — but an Aether library embedded in a host that has called
// setlocale(LC_ALL, "") (GTK, PHP, countless C/C++ apps) inherits that host's
// locale, and then string.to_float("3.14") FAILS to parse under any
// comma-decimal locale. Fixing that by calling setlocale ourselves is not an
// option: it is process-global, it is not ours to change as a library, and
// Aether runs its own threads (actors, scheduler, worker pool, HTTP accept
// threads) so mutating it would be a data race in our own runtime.
//
// Instead we pin the locale per call, by the cheapest mechanism the platform
// offers — see AETHER_HAS_LOCALE_CONV in the .c file.

#ifndef AETHER_LOCALE_NUM_H
#define AETHER_LOCALE_NUM_H

#include <stddef.h>
#include <math.h>   /* signbit, aether_integral_double_text */

#ifdef __cplusplus
extern "C" {
#endif

// Format `value` into `buf` using `fmt`, always with '.' as the decimal
// separator. `fmt` must be a single float conversion — "%g", "%.17g", "%f"
// and friends; this is NOT a general printf passthrough (no extra arguments
// are forwarded).
//
// Returns C99 snprintf semantics on EVERY platform: the number of characters
// that would have been written excluding the NUL, or negative on encoding
// error. `buf` is always NUL-terminated when `n > 0`, including on truncation
// and on the negative-return path.
//
// "%g" and "%f", plain or with a precision up to 17, what interpolation,
// string.from_float, JSON and print use, are written without snprintf (#3844):
// the same text, several times sooner. A value it cannot round for certain
// still goes to libc, and so does a "%f" of more than 17 digits.
int aether_c_snprintf_double(char* buf, size_t n, const char* fmt, double value);

// The same for a long double, with an "L" conversion ("%Lg", "%Lf"), as
// interpolation and print of a long double use (#3525).
int aether_c_snprintf_long_double(char* buf, size_t n, const char* fmt, long double value);

// #3828: an integral double's text as "%.<precision>g" writes it, without a
// call into snprintf, in `buf` (at least 24 bytes, NUL-terminated); returns
// its length, or 0 when `value` is not integral with |value| < `limit`,
// where the caller formats it as before. `limit` is 10^precision: 1e6 for
// "%g", 1e15 for "%.15g". Below it %g writes an integral value with no
// exponent and no fraction, so the text is its digits, and "-0" for -0.0:
// the same bytes snprintf writes, in every locale (there is no radix). A
// NaN or an infinity fails the range test.
static inline int aether_integral_double_text(char* buf, double value, double limit) {
    if (!(value > -limit && value < limit)) return 0;
    long long i = (long long)value;
    if ((double)i != value) return 0;
    char tmp[24];
    char* end = tmp + sizeof(tmp);
    char* p = end;
    unsigned long long m = i < 0 ? 0ULL - (unsigned long long)i : (unsigned long long)i;
    do {
        *--p = (char)('0' + (int)(m % 10));
        m /= 10;
    } while (m);
    /* -0.0: the only integral value below zero whose integer is 0. */
    if (i < 0 || (i == 0 && signbit(value))) *--p = '-';
    int n = (int)(end - p);
    for (int k = 0; k < n; k++) buf[k] = p[k];
    buf[n] = '\0';
    return n;
}

// strtod/strtof with '.' as the decimal separator regardless of locale.
// `errno` and `endptr` follow the standard functions exactly, so existing
// ERANGE and trailing-garbage checks keep working unchanged. The C99
// "inf" / "infinity" / "nan" spellings (any case, optionally signed) and
// hexadecimal constants ("0x1.8p3", correctly rounded to the result type)
// parse the same on every platform, msvcrt included (#2472, #2508).
double aether_c_strtod(const char* s, char** endptr);
float  aether_c_strtof(const char* s, char** endptr);

// TEST-ONLY. Sets the PROCESS-GLOBAL locale via setlocale(LC_ALL, name) —
// precisely the thing the rest of this header exists to avoid doing. It is
// here so locale regression tests can reproduce the embedded-host scenario
// in-process; call it only from a single-threaded test main, before any
// actor, scheduler or worker thread exists.
//
// Returns 1 if the locale was applied, 0 if it is not installed on this
// machine (callers should print a visible SKIP and pass).
int aether_test_setlocale(const char* name);

// TEST-ONLY. The radix BYTE the calling thread would format with, 0 if
// unavailable. A byte, not a pointer: two calls would alias one buffer.
int aether_test_decimal_point(void);

#ifdef __cplusplus
}
#endif

#endif // AETHER_LOCALE_NUM_H
