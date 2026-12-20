# Undefined behaviour: what C leaves undefined, and what Aether does

Aether compiles to C, and C leaves a long list of operations undefined: the
compiler may assume they never happen, and a program that does one can do
anything. Each row below names one, says what Aether does instead, and how
sure that is:

| Status | Meaning |
|---|---|
| **Defined** | Aether gives it a meaning, the same on every target, and documents it. |
| **Rejected** | A compile error, or a named panic at run time where the compiler cannot see it. |
| **Partly** | Covered for the common cases, with a gap the row names. |
| **C's rules** | Left to C: the program is responsible. |
| **To confirm** | Believed true; not yet written down or tested as a rule. |

None of the checks costs anything where an operand is a constant that keeps C
defined (a divisor other than `0` and `-1`, a shift count inside the width, a
float constant inside the target's range): there it is C's own operator.

## Integers

The integer rules follow Java's, the same on every target (#3524). Detail:
[Integer edge cases](language-reference.md#integer-edge-cases-division-shifts-and-float-conversion).

| C undefined behaviour | Aether | Status |
|---|---|---|
| Signed overflow (`INT_MAX + 1`) | Wraps in two's complement. Every compile of generated C carries `-fwrapv` ([build-system.md](build-system.md#integer-semantics--fwrapv)); a constant expression that overflows is warning W1003 | Defined |
| `x / 0`, `x % 0` on an integer | A panic with the category `division_by_zero` and the source position, which `catch` receives. In a `const` or module `var` initializer, a compile error | Rejected |
| The most negative value `/ -1` | The same value (`-2147483648 / -1` is `-2147483648`); `% -1` is `0` | Defined |
| Shift count at or past the width, or negative | Masked to the width: `n & 31` for `int`, `uint32` and narrower, `n & 63` for `long` and `uint64`. A constant count is masked at compile time | Defined |
| Left shift into the sign bit | Wraps: `1 << 31` is `-2147483648` | Defined |
| A float out of an integer type's range, or NaN, converted to it | Truncates toward zero and saturates at the type's range; NaN is `0` | Defined |
| The same on integer lanes (`i32x4`, `i64x2`, `i16x8`, `i32x8`) | The rules above, lane by lane; a `0` in any divisor lane panics | Defined |

Float `%` by zero is NaN, as float `/` by zero is infinity: IEEE 754, not
undefined in C either, listed here because it is not a panic.

Each float operation is rounded on its own: `a * b + c` is a rounded product,
then a rounded sum, under every compiler and at every `-O` level. C lets the
compiler fuse the two into one rounding, and Clang does by default, so generated
C is compiled with `-ffp-contract=off`
([build-system.md](build-system.md#float-semantics--ffp-contractoff)).
`math.fma(a, b, c)` is the fused form, asked for.

## Memory and bounds

| C undefined behaviour | Aether | Status |
|---|---|---|
| Index outside a fixed-size array `T[N]` | A panic naming the line, index and length (`array index 4 out of range for length 3`); a constant index out of range is a compile error | Rejected |
| Index outside a slice, or negative | A panic: `slice index 5 out of range for length 3` | Rejected |
| Reading past the end of a string | A panic; `s[len]` is the terminator, `0` | Rejected |
| Writing to a string literal | A compile error (E0200), or a named panic through a view the checker cannot see | Rejected |
| Growing (reallocating) memory the program does not own | E0200 or E0901 where the checker sees it, a named panic elsewhere | Rejected |
| A borrowed pointer outliving its owner | Ownership rules: `@keep` and `@into` parameters, E0902 for a borrowed `ptr` put into a list or map, owned slices freed at scope exit ([memory-management.md](memory-management.md)) | Partly: values Aether owns; a raw `ptr` is not tracked |
| Use after free, double free through a raw `ptr` | Not checked: `ptr` is the C-interop type | C's rules |
| Reading an uninitialized local | A local declared without a value (`int x`, `int[3] k`, `P p`) starts at its type's zero value: `0`, `false`, `null`, an all-zero array or struct; a name first bound in a branch not taken, or read in a loop before its binding, reads that zero too ([language reference](language-reference.md#variables); test `tests/regression/test_declared_local_starts_at_zero.ae`, #3114) | Defined |

## Control flow

| C undefined behaviour | Aether | Status |
|---|---|---|
| Falling off the end of a non-void function | A compile error (E0200): a function that returns a value on one path returns one on every path | Rejected |
| Returning the wrong number of values | E0200 | Rejected |

## Concurrency

| C undefined behaviour | Aether | Status |
|---|---|---|
| A data race on shared memory | Actors own their state and talk by message. A payload holding pointers can still alias its sender's copy unless it is sent as `Isolated[T]`, which the compiler makes move-only ([isolated.md](isolated.md)) | Partly |

## Where C's rules still apply

| Code | Rules |
|---|---|
| Inside an `extern` C function, and memory reached through a raw `ptr` | C's own. Inside a sandboxed closure an `extern` call is not yet checked: see the proposed fix in [containment-sandbox.md](containment-sandbox.md#proposed-fix-compiler-enforced-extern-check) |
| C code an Aether program links (`@source`, contrib modules) | C's own |

## Keeping this current

A row moves from **To confirm** to another status when a test holds it and
the language reference says it. A change that defines or rejects another C
undefined behaviour adds a row here.
