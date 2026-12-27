# std.math

Floating-point maths and integer helpers.

The float functions mirror C's `math.h` (`sqrt`, `pow`, the trigonometric
and logarithmic families) over Aether's `float` (a double). The integer
helpers carry an explicit suffix (`abs_int`, `min_int`) because Aether does
not overload on argument type.

```aether,run
import std.math

main() {
    println("sqrt(16)  = ${math.sqrt(16.0)}")
    println("abs_int(-3) = ${math.abs_int(-3)}")
}
```
```output
sqrt(16)  = 4
abs_int(-3) = 3
```

Float formatting here follows the C locale, so `4` prints as `4` on every
platform. Rendering a number for a person to read (with grouping and a
locale-appropriate decimal separator) is `std.number`'s job.

## Exports

`sqrt`, `pow`, `exp`, `log`, `log10`, `sin`, `cos`, `tan`, `asin`, `acos`,
`atan`, `atan2`, `floor`, `ceil`, `round`, `lrint`, `deg_to_rad`, `rad_to_deg`;
`erf`, `erfc`, `tgamma`, `lgamma` (C99 7.12.8: see below); `fma`;
`abs_int`, `abs_float`, `min_int`, `max_int`, `min_float`, `max_float`,
`clamp_int`, `clamp_float`; `random_seed`, `random_int`, `random_float`; and
the constants `pi`, `tau`, `e`.

The error and gamma functions are libm's, with what each does at its edges
stated in `module.ae`. `erfc(x)` is computed directly, so a normal tail keeps
its digits: `0.5 * math.erfc(z / math.sqrt(2.0))` is P(Z > z) even where it
is 1e-45. `tgamma` has poles at 0 and NaN at the negative integers, and is
+inf from 171.62 up on every platform (MinGW-w64's libm alone returns NaN
there, from about 1000). `lgamma` is log |Gamma(x)| without the sign, and
does not touch the C library's shared sign word where the platform has the
reentrant lgamma_r, so several threads may call it at once.

`pow` of 10.0 to a whole power n is exact: the double nearest 10^n, on every
platform, where a C library's own `pow` can be an ulp or more off (glibc's at
10^23, MinGW's at most powers past 10^33). Any other `pow` is libm's.

`fma(a, b, c)` is `a * b + c` rounded once. Aether rounds each operation on
its own, so a written `a * b + c` is never fused, by any compiler at any -O
level (#4092): `math.fma(0.1, 10.0, -1.0)` is 5.55e-17, where
`0.1 * 10.0 + -1.0` is 0. Where the target has no FMA instruction it is
libm's software fma: exact, and much slower.

Single precision, for `f32` code (#2151): `sqrt_f32`, `abs_f32`, `min_f32`,
`max_f32`, `clamp_f32`, `sin_f32`, `cos_f32`, `tan_f32`, `atan2_f32`,
`floor_f32`, `ceil_f32`, `pow_f32`, `exp_f32`, libm's f-suffixed functions (sqrtf, fabsf, ...), an
`f32` in and an `f32` out, so `math.sqrt_f32(dot(v, v))` in an `f32`
pipeline is one float `sqrt`. The double functions take an `f32` too, but
widen it and return `float`.

`random_*` is a plain PRNG for simulation and sampling, not a CSPRNG. Use
`std.cryptography.random_bytes` for anything security-bearing. It is
splitmix64: the same seed gives the same sequence on every platform.
`random_int(min, max)` is uniform over `[min, max]`, both ends included, for
any pair of ints. `random_float()` is uniform over `[0, 1)`, never 1.0, so a
random index computed as floor(random_float() * count) is always below count.

`abs_int(INT_MIN)` is `INT_MIN`: an `int` wraps, and its most negative value
has no positive counterpart. `min_float` / `max_float` return the other
operand when one is NaN, whichever side it is on.

`round` and `lrint` both round to nearest but differ in two ways that matter:

| | returns | halfway cases |
|---|---|---|
| `round(x)` | float | away from zero: `round(0.5)` is 1.0 |
| `lrint(x)` | long | to even: `lrint(0.5)` is 0, `lrint(1.5)` is 2 |

Use `lrint` when you want an integer out, rather than `round(x) as int`: it
saves the cast, and `as int` truncates, so `round` composed with a cast is only
correct because `round` has already moved the value to a whole number.

`lrint` also exists so callers do not declare `extern lrint` themselves. An
Aether extern cannot spell libm's prototype: an Aether long return emits C
int64_t and an int return emits C int, and C's own long type is neither, so
such a declaration collides with the one in math.h. The collision is invisible
on Linux, where int64_t and long are the same type, and a hard error on
macOS/iOS, where int64_t is long long.
