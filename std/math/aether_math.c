#include "aether_math.h"
#include "aether_math_inline.h"
#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

// Basic math operations
// |x|. Aether's int wraps, and INT_MIN has no positive counterpart in an
// int, so abs_int(INT_MIN) is INT_MIN (as in Java and Go). Negated in
// unsigned arithmetic, where that is defined: `-x` overflowed, which C
// leaves undefined.
int math_abs_int(int x) {
    return aether_math_abs_int_inline(x);
}

double math_abs_float(double x) {
    return aether_math_abs_float_inline(x);
}

int math_min_int(int a, int b) {
    return aether_math_min_int_inline(a, b);
}

int math_max_int(int a, int b) {
    return aether_math_max_int_inline(a, b);
}

// fmin/fmax: when one side is NaN the other is returned, whichever side it
// is on. A `<` pick returned b for min(NaN, 1) but NaN for min(1, NaN).
double math_min_float(double a, double b) {
    return aether_math_min_float_inline(a, b);
}

double math_max_float(double a, double b) {
    return aether_math_max_float_inline(a, b);
}

int math_clamp_int(int x, int min, int max) {
    return aether_math_clamp_int_inline(x, min, max);
}

double math_clamp_float(double x, double min, double max) {
    return aether_math_clamp_float_inline(x, min, max);
}

// Advanced math
double math_sqrt(double x) {
    return aether_math_sqrt_inline(x);
}

// Single precision (#2151). fminf/fmaxf rather than a `<` pick: they
// return the non-NaN operand when one side is NaN, as the double
// versions below do through fmin/fmax.
float math_sqrt_f32(float x) { return aether_math_sqrt_f32_inline(x); }
float math_abs_f32(float x) { return aether_math_abs_f32_inline(x); }
float math_min_f32(float a, float b) { return aether_math_min_f32_inline(a, b); }
float math_max_f32(float a, float b) { return aether_math_max_f32_inline(a, b); }
float math_clamp_f32(float x, float min, float max) {
    return aether_math_clamp_f32_inline(x, min, max);
}
float math_sin_f32(float x) { return sinf(x); }
float math_cos_f32(float x) { return cosf(x); }
float math_tan_f32(float x) { return tanf(x); }
float math_atan2_f32(float y, float x) { return atan2f(y, x); }
float math_floor_f32(float x) { return aether_math_floor_f32_inline(x); }
float math_ceil_f32(float x) { return aether_math_ceil_f32_inline(x); }
float math_pow_f32(float base, float exp) { return powf(base, exp); }
float math_exp_f32(float x) { return expf(x); }

/* 10^n for every n a double holds, -323 to 308, each the nearest double: the
 * C compiler rounds a literal correctly, and pow() need not. glibc's gives
 * 1e23 and 1e210 an ulp off, and MinGW's most of them past 1e33. */
static const double g_pow10[] = {
    1e-323, 1e-322, 1e-321, 1e-320, 1e-319, 1e-318, 1e-317, 1e-316, 1e-315, 1e-314,
    1e-313, 1e-312, 1e-311, 1e-310, 1e-309, 1e-308, 1e-307, 1e-306, 1e-305, 1e-304,
    1e-303, 1e-302, 1e-301, 1e-300, 1e-299, 1e-298, 1e-297, 1e-296, 1e-295, 1e-294,
    1e-293, 1e-292, 1e-291, 1e-290, 1e-289, 1e-288, 1e-287, 1e-286, 1e-285, 1e-284,
    1e-283, 1e-282, 1e-281, 1e-280, 1e-279, 1e-278, 1e-277, 1e-276, 1e-275, 1e-274,
    1e-273, 1e-272, 1e-271, 1e-270, 1e-269, 1e-268, 1e-267, 1e-266, 1e-265, 1e-264,
    1e-263, 1e-262, 1e-261, 1e-260, 1e-259, 1e-258, 1e-257, 1e-256, 1e-255, 1e-254,
    1e-253, 1e-252, 1e-251, 1e-250, 1e-249, 1e-248, 1e-247, 1e-246, 1e-245, 1e-244,
    1e-243, 1e-242, 1e-241, 1e-240, 1e-239, 1e-238, 1e-237, 1e-236, 1e-235, 1e-234,
    1e-233, 1e-232, 1e-231, 1e-230, 1e-229, 1e-228, 1e-227, 1e-226, 1e-225, 1e-224,
    1e-223, 1e-222, 1e-221, 1e-220, 1e-219, 1e-218, 1e-217, 1e-216, 1e-215, 1e-214,
    1e-213, 1e-212, 1e-211, 1e-210, 1e-209, 1e-208, 1e-207, 1e-206, 1e-205, 1e-204,
    1e-203, 1e-202, 1e-201, 1e-200, 1e-199, 1e-198, 1e-197, 1e-196, 1e-195, 1e-194,
    1e-193, 1e-192, 1e-191, 1e-190, 1e-189, 1e-188, 1e-187, 1e-186, 1e-185, 1e-184,
    1e-183, 1e-182, 1e-181, 1e-180, 1e-179, 1e-178, 1e-177, 1e-176, 1e-175, 1e-174,
    1e-173, 1e-172, 1e-171, 1e-170, 1e-169, 1e-168, 1e-167, 1e-166, 1e-165, 1e-164,
    1e-163, 1e-162, 1e-161, 1e-160, 1e-159, 1e-158, 1e-157, 1e-156, 1e-155, 1e-154,
    1e-153, 1e-152, 1e-151, 1e-150, 1e-149, 1e-148, 1e-147, 1e-146, 1e-145, 1e-144,
    1e-143, 1e-142, 1e-141, 1e-140, 1e-139, 1e-138, 1e-137, 1e-136, 1e-135, 1e-134,
    1e-133, 1e-132, 1e-131, 1e-130, 1e-129, 1e-128, 1e-127, 1e-126, 1e-125, 1e-124,
    1e-123, 1e-122, 1e-121, 1e-120, 1e-119, 1e-118, 1e-117, 1e-116, 1e-115, 1e-114,
    1e-113, 1e-112, 1e-111, 1e-110, 1e-109, 1e-108, 1e-107, 1e-106, 1e-105, 1e-104,
    1e-103, 1e-102, 1e-101, 1e-100, 1e-99, 1e-98, 1e-97, 1e-96, 1e-95, 1e-94,
    1e-93, 1e-92, 1e-91, 1e-90, 1e-89, 1e-88, 1e-87, 1e-86, 1e-85, 1e-84,
    1e-83, 1e-82, 1e-81, 1e-80, 1e-79, 1e-78, 1e-77, 1e-76, 1e-75, 1e-74,
    1e-73, 1e-72, 1e-71, 1e-70, 1e-69, 1e-68, 1e-67, 1e-66, 1e-65, 1e-64,
    1e-63, 1e-62, 1e-61, 1e-60, 1e-59, 1e-58, 1e-57, 1e-56, 1e-55, 1e-54,
    1e-53, 1e-52, 1e-51, 1e-50, 1e-49, 1e-48, 1e-47, 1e-46, 1e-45, 1e-44,
    1e-43, 1e-42, 1e-41, 1e-40, 1e-39, 1e-38, 1e-37, 1e-36, 1e-35, 1e-34,
    1e-33, 1e-32, 1e-31, 1e-30, 1e-29, 1e-28, 1e-27, 1e-26, 1e-25, 1e-24,
    1e-23, 1e-22, 1e-21, 1e-20, 1e-19, 1e-18, 1e-17, 1e-16, 1e-15, 1e-14,
    1e-13, 1e-12, 1e-11, 1e-10, 1e-9, 1e-8, 1e-7, 1e-6, 1e-5, 1e-4,
    1e-3, 1e-2, 1e-1, 1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6,
    1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15, 1e16,
    1e17, 1e18, 1e19, 1e20, 1e21, 1e22, 1e23, 1e24, 1e25, 1e26,
    1e27, 1e28, 1e29, 1e30, 1e31, 1e32, 1e33, 1e34, 1e35, 1e36,
    1e37, 1e38, 1e39, 1e40, 1e41, 1e42, 1e43, 1e44, 1e45, 1e46,
    1e47, 1e48, 1e49, 1e50, 1e51, 1e52, 1e53, 1e54, 1e55, 1e56,
    1e57, 1e58, 1e59, 1e60, 1e61, 1e62, 1e63, 1e64, 1e65, 1e66,
    1e67, 1e68, 1e69, 1e70, 1e71, 1e72, 1e73, 1e74, 1e75, 1e76,
    1e77, 1e78, 1e79, 1e80, 1e81, 1e82, 1e83, 1e84, 1e85, 1e86,
    1e87, 1e88, 1e89, 1e90, 1e91, 1e92, 1e93, 1e94, 1e95, 1e96,
    1e97, 1e98, 1e99, 1e100, 1e101, 1e102, 1e103, 1e104, 1e105, 1e106,
    1e107, 1e108, 1e109, 1e110, 1e111, 1e112, 1e113, 1e114, 1e115, 1e116,
    1e117, 1e118, 1e119, 1e120, 1e121, 1e122, 1e123, 1e124, 1e125, 1e126,
    1e127, 1e128, 1e129, 1e130, 1e131, 1e132, 1e133, 1e134, 1e135, 1e136,
    1e137, 1e138, 1e139, 1e140, 1e141, 1e142, 1e143, 1e144, 1e145, 1e146,
    1e147, 1e148, 1e149, 1e150, 1e151, 1e152, 1e153, 1e154, 1e155, 1e156,
    1e157, 1e158, 1e159, 1e160, 1e161, 1e162, 1e163, 1e164, 1e165, 1e166,
    1e167, 1e168, 1e169, 1e170, 1e171, 1e172, 1e173, 1e174, 1e175, 1e176,
    1e177, 1e178, 1e179, 1e180, 1e181, 1e182, 1e183, 1e184, 1e185, 1e186,
    1e187, 1e188, 1e189, 1e190, 1e191, 1e192, 1e193, 1e194, 1e195, 1e196,
    1e197, 1e198, 1e199, 1e200, 1e201, 1e202, 1e203, 1e204, 1e205, 1e206,
    1e207, 1e208, 1e209, 1e210, 1e211, 1e212, 1e213, 1e214, 1e215, 1e216,
    1e217, 1e218, 1e219, 1e220, 1e221, 1e222, 1e223, 1e224, 1e225, 1e226,
    1e227, 1e228, 1e229, 1e230, 1e231, 1e232, 1e233, 1e234, 1e235, 1e236,
    1e237, 1e238, 1e239, 1e240, 1e241, 1e242, 1e243, 1e244, 1e245, 1e246,
    1e247, 1e248, 1e249, 1e250, 1e251, 1e252, 1e253, 1e254, 1e255, 1e256,
    1e257, 1e258, 1e259, 1e260, 1e261, 1e262, 1e263, 1e264, 1e265, 1e266,
    1e267, 1e268, 1e269, 1e270, 1e271, 1e272, 1e273, 1e274, 1e275, 1e276,
    1e277, 1e278, 1e279, 1e280, 1e281, 1e282, 1e283, 1e284, 1e285, 1e286,
    1e287, 1e288, 1e289, 1e290, 1e291, 1e292, 1e293, 1e294, 1e295, 1e296,
    1e297, 1e298, 1e299, 1e300, 1e301, 1e302, 1e303, 1e304, 1e305, 1e306,
    1e307, 1e308,
};

double math_pow(double base, double exp) {
    if (base == 10.0 && exp >= -323.0 && exp <= 308.0) {
        int n = (int)exp;
        if ((double)n == exp) return g_pow10[n + 323];
    }
    return pow(base, exp);
}

double math_sin(double x) {
    return sin(x);
}

double math_cos(double x) {
    return cos(x);
}

double math_tan(double x) {
    return tan(x);
}

double math_asin(double x) {
    return asin(x);
}

double math_acos(double x) {
    return acos(x);
}

double math_atan(double x) {
    return atan(x);
}

double math_atan2(double y, double x) {
    return atan2(y, x);
}

double math_floor(double x) {
    return aether_math_floor_inline(x);
}

double math_ceil(double x) {
    return aether_math_ceil_inline(x);
}

double math_round(double x) {
    return aether_math_round_inline(x);
}

/* Round to nearest and return an INTEGER type, unlike math_round which rounds
 * correctly but hands back a double that the caller must then cast.
 *
 * This exists so callers do not declare `extern lrint` themselves. An Aether
 * extern cannot spell libm's prototype: `-> long` emits int64_t and `-> int`
 * emits int, and C `long` is neither, so every such declaration collides with
 * <math.h> and clang warns (-Wincompatible-library-redeclaration) in every
 * generated program that uses it. Declaring it once here, in C, against the
 * real header is the only place the prototype can be correct.
 *
 * int64_t, not long, is the return type: it is what an Aether `-> long` binds
 * to, and it is the same width on every LP64 target while being well-defined
 * on LLP64 (Windows) where long is 32 bits and would silently narrow.
 *
 * NB this rounds half-to-EVEN (lrint honours the current rounding mode, which
 * defaults to FE_TONEAREST), whereas math_round rounds half-away-from-zero:
 * math_lrint(0.5) == 0 but math_round(0.5) == 1.0. That is the documented
 * difference between the two, not an accident — callers converting a
 * hand-rolled `extern lrint` keep their existing behaviour by using this. */
int64_t math_lrint(double x) {
    return (int64_t)llrint(x);
}

double math_log(double x) {
    return log(x);
}

double math_log10(double x) {
    return log10(x);
}

double math_exp(double x) {
    return exp(x);
}

/* Error and gamma functions, C99 7.12.8 (#3984). libm's, as the rest. */
double math_erf(double x) {
    return erf(x);
}

double math_erfc(double x) {
    return erfc(x);
}

/* One rounding (#4092): Aether rounds a written a*b+c twice. */
double math_fma(double a, double b, double c) {
    return fma(a, b, c);
}

/* Gamma rises for x > 2 and Gamma(172) = 1.24e309 is past the largest
 * double, so from 172 up the result is +inf (a range error) on every
 * platform. Said here because MinGW-w64's libm returns NaN there instead,
 * from somewhere between 500 and 1000 up. Below 172 (and for NaN, which
 * fails the compare) it is libm's. */
double math_tgamma(double x) {
    if (x >= 172.0) return HUGE_VAL;
    return tgamma(x);
}

/* lgamma stores the sign of Gamma(x) in the global `signgam` as well, so
 * two threads calling it race on that word. lgamma_r returns the sign in
 * the caller's int instead; glibc, musl, the BSDs and Apple's libm all have
 * it (declared here, since their headers declare it only under
 * _DEFAULT_SOURCE, _REENTRANT and the like). Elsewhere (MinGW, newlib) it is
 * lgamma, whose result is the same; only the sign word, which this does
 * not read, is shared. */
#if defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__) || \
    defined(__NetBSD__) || defined(__OpenBSD__) || defined(__DragonFly__)
double lgamma_r(double x, int* sign);
double math_lgamma(double x) {
    int sign;
    return lgamma_r(x, &sign);
}
#else
double math_lgamma(double x) {
    return lgamma(x);
}
#endif

// Random numbers

/* splitmix64 (Steele, Lea, Flood 2014): a 64-bit state, one add and three
 * mixing steps per draw, full period, and well distributed in every bit. It
 * replaces rand(), whose RAND_MAX is 32767 on Windows: random_int(0, 1000000)
 * never went above 32767 there, `rand() % range` was biased, and
 * `max - min + 1` over the whole int range overflowed to 0 and divided by
 * zero. Same seed, same sequence, on every platform.
 *
 * The state is one process-wide word that actors draw from on their worker
 * threads (rand() took a lock), so the step is an atomic add: two threads
 * drawing at once get two distinct steps of the sequence instead of one
 * lost update and the same number twice. For one thread the sequence after
 * random_seed is the same as before. The first draw seeds from the clock
 * once, whichever thread gets there first. */
static _Atomic uint64_t random_state = 0;
static atomic_int random_initialized = 0;

#define RANDOM_GOLDEN 0x9E3779B97F4A7C15ULL

static uint64_t random_next(void) {
    uint64_t z = atomic_fetch_add_explicit(&random_state, RANDOM_GOLDEN,
                                           memory_order_relaxed) + RANDOM_GOLDEN;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

void math_random_seed(unsigned int seed) {
    atomic_store_explicit(&random_state, (uint64_t)seed, memory_order_relaxed);
    atomic_store_explicit(&random_initialized, 1, memory_order_release);
}

static void random_seed_once(void) {
    int expected = 0;
    if (atomic_load_explicit(&random_initialized, memory_order_acquire)) return;
    /* The first caller seeds; a second one arriving meanwhile draws from
     * the seeded state rather than resetting it. */
    if (atomic_compare_exchange_strong(&random_initialized, &expected, 2)) {
        atomic_store_explicit(&random_state, (uint64_t)time(NULL), memory_order_relaxed);
        atomic_store_explicit(&random_initialized, 1, memory_order_release);
    } else {
        while (atomic_load_explicit(&random_initialized, memory_order_acquire) != 1) { }
    }
}

/* A uniform int in [min, max], both ends included. The span is computed in
 * 64 bits (at most 2^32, so it cannot overflow), and draws below
 * 2^64 mod span are rejected so every value is equally likely. */
int math_random_int(int min, int max) {
    random_seed_once();
    if (min >= max) return min;
    uint64_t span = (uint64_t)((int64_t)max - (int64_t)min) + 1u;
    uint64_t floor_ = (0u - span) % span;
    uint64_t r;
    do { r = random_next(); } while (r < floor_);
    return (int)((int64_t)min + (int64_t)(r % span));
}

/* A uniform float in [0, 1): the top 53 bits of a draw, scaled by 2^-53,
 * so every representable step is equally likely and 1.0 is never returned
 * (`floor(random_float() * n)` stays below n). */
double math_random_float(void) {
    random_seed_once();
    return (double)(random_next() >> 11) * (1.0 / 9007199254740992.0);
}

// Function-constants — see header comment.
double math_pi(void)         { return 3.14159265358979323846; }
double math_tau(void)        { return 6.28318530717958647692; }
double math_e(void)          { return 2.71828182845904523536; }
double math_deg_to_rad(void) { return 0.017453292519943295; }  /* PI/180 */
double math_rad_to_deg(void) { return 57.29577951308232; }     /* 180/PI */
