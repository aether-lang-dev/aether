# Compile-time constant evaluation (phase-1)

Aether's `const` is *substitution-at-each-use*: the compiler inlines the
RHS expression at every reference rather than allocating storage. For a
literal (`const PI = 3.14`) that is exactly right. For an arbitrary call
(`const G = make_thing()`) it is silently wrong, every reference would
re-run the call, re-allocating / re-side-effecting. The typechecker
therefore rejects non-constant const initializers.

Phase-1 extends the set of initializers the compiler can
evaluate *at compile time*, folding them to a plain literal before
codegen so they inline correctly and run once, not per use. It is a
**hard-whitelisted folder, not an interpreter**.

## What folds

| Initializer | Folds to | Notes |
|---|---|---|
| `2 + 3 * 4` (arithmetic on numeric literals: `+ - * / %`) | `14` | Predates phase-1; in the kind the generated C computes in: `int` wraps at 32 bits (with [W1003](language-reference.md#constant-expression-overflow-w1003)), `long` at 64, `uint64` is unsigned, anything with a float is a double. `0x`/`0o`/`0b` spellings fold; a duration literal is left to the runtime. Division/modulo by zero is *not* folded. |
| `string.from_int(<int const>)` | `"42"` | Folded in 32-bit width. |
| `string.from_long(<int const>)` | `"9999999999"` | Folded in 64-bit width. |
| `string.from_float(<num const>)` | `"3.14"` | `%g` formatting. |
| `string.concat(<str const>, <str const>)` | `"ab"` | Both operands must be string literals (or fold to them). |
| `const A: int[3] = [1, 2, 3]` / `const A[] = [...]` | `static const int A[] = {1, 2, 3}` | Const array literal. Every element must itself be a compile-time constant. |
| `const PTS[] = [XY { x: 1, y: 2 }, ...]` / `const ORIGIN = XY { x: 0, y: 0 }` | `static const XY PTS[] = { { .x = 1, .y = 2 }, ... }` | A struct literal whose every field is a compile-time constant (a literal, a negative, a string, another const, or a nested such literal) is a constant, so a `const` of one, or an array of them, is a lookup table of records. One non-constant field (a call) is still the E0200 error. |
| `var g: Pair = Pair { a: 0, b: 0 }` (a module-level `var`) | `static Pair g = { .a = 0, .b = 0 }` | A struct literal whose every field is a compile-time constant or such a literal itself, nested ones included (#2590). Only a `var`: a `const` is substituted at each use. |

Folds compose: `string.concat(string.from_int(1), "x")` folds to `"1x"`
because the optimizer recurses into arguments before folding the
enclosing call.

These also work inside another const: `const HALF = MAX / 2` where `MAX`
is itself a const.

## What does NOT fold (and why)

- **Any function call outside the whitelist**, e.g. `string.upper(...)`,
  `string.trim(...)`, a user function, an `extern`, `malloc`. Even though
  some of these are pure, they are rejected in a const initializer with:

  > `const initializer must be a compile-time constant expression, …`

  This is deliberate. A *general* compile-time evaluator would be able to
  synthesize `std.fs` / `std.net` calls and evaluate them at build time,
  which would run filesystem / network code **past the `--emit=lib`
  capability gate**, the gate that decides which side effects a compiled
  artifact is allowed to perform. By folding *only* an explicit,
  audited whitelist of pure value conversions, the build step performs no
  I/O and grants no capability it would not otherwise grant.

- **`string + string`**, the `+` operator is not defined for strings
  anywhere in Aether (it is rejected at typecheck with
  `'+' is not defined for strings`). Build a constant string with
  `string.concat(...)` instead. `const G = "a" + "b"` does **not** work
  by design; `const G = string.concat("a", "b")` does.

- **Struct literals with a non-constant field**, **member access**, and
  **non-constant array elements**, rejected (a struct literal of constants is
  accepted, above); each would either allocate fresh per use or is
  not a value the substitution model can inline.

- **Out-of-range / undefined folds**, a `string.from_int` argument that
  does not fit in 32 bits, or a division by zero, is **not** folded. The
  expression is left as-is rather than producing a silently-wrong
  literal. (For `from_int` the result would have been the runtime
  32-bit-truncated call, so leaving it untouched preserves existing
  behaviour exactly.)

## Where it lives

- **Whitelist gate (accept/reject):** `is_const_expression` /
  `is_const_expr_call` in `compiler/analysis/typechecker.c`. Runs during
  typecheck; admits exactly the whitelist, rejects everything else with a
  source-mapped diagnostic.
- **Folder (call → literal):** `fold_const_string_call` and the
  `AST_FUNCTION_CALL` / `AST_CONST_DECLARATION` arms of
  `optimize_constant_folding` in `compiler/codegen/optimizer.c`. Runs
  after typecheck, before codegen. The two lists are kept byte-for-byte
  in sync (`is_whitelisted_string_call` ↔ the typechecker whitelist).
- **Lowering:** a folded scalar const lowers to `static const T NAME =
  (value)`; a const array lowers to `static const T NAME[] = {…}`
  (`compiler/codegen/codegen_stmt.c` for locals,
  `compiler/codegen/codegen.c` for module-level). A module-level constant
  of the program itself is emitted as `ae_const_NAME`, out of the way of
  any C header's names (#2292); an imported module's carries its module
  prefix.

## Phase-1 scope

Phase-1 is intentionally narrow: arithmetic on numeric literals, the four
whitelisted `string.*` conversions, and constant array literals. There is
no general const evaluator, no compile-time loop unrolling beyond the
existing closed-form loop passes, and no evaluation of user functions. Any
broadening of the whitelist must preserve the capability-gate invariant
above: only pure, I/O-free value conversions are ever eligible.

## Purity introspection: `__pure(fn)`

A separate whole-program analysis assigns every function a **purity** bit, and
the compile-time builtin `__pure(funcName)` folds to a `true`/`false` constant
reflecting it:

```aether,fragment
let safe = __pure(transform)           // bool constant, no runtime cost
if __pure(parse_config) { ... }        // branch on purity; folded to a literal
```

`__pure` folds during typecheck, so it is usable anywhere an expression is
(a `let` initializer, an `if` condition, a comparison). It is *not* a valid
`when` condition: `when` is resolved before typecheck (`resolve_when_statements`,
`compiler/codegen/optimizer.c`), so it never sees the folded bool and rejects
`when __pure(fn)` with "`when` condition is not a compile-time constant".
`when` conditions are limited to `target.os`/`target.arch` comparisons, bool
literals, and `&&`/`||`/`!` combinations of those.

A function is **pure** when, transitively, it:

- reaches no fs/net/os capability call (`file.*`/`dir.*`/`path.*`, `tcp.*`/
  `http.*`, `os.*` time/exec live under `os`), and
- mutates no caller-visible state, neither a parameter's pointee (`p.field =
  …`, `p[i] = …`) nor a module-level global.

`__pure` names the function as a call to it is named where the query is
written (#3952): the program's own `f`, a module's `mod.f` (`__pure(shapes.area)`),
through an alias (`import shapes as sh`, `__pure(sh.area)`), a selectively
imported `f`, or a module's own bare `f` in its own body. A module's function
is judged by the same scan as the program's. A name that names no function is
an error naming it, with the closest function's name (``__pure` names no
function 'local_aera'``, `did you mean 'local_area'?`); so is a name that is a
local or a constant, not a function.

The analysis is **conservative**: a function whose body it cannot see (an
`extern`, or a builtin) is treated as impure, and a raw `extern` call
inside a body is opaque and left unjudged (the same boundary the `--with=` gate
and effect tags have). A qualified call into an imported Aether module
(`mod.fn()`) is followed into that module's function, so a setter reached
through an import makes its caller impure just as a local one does. A call is
judged by what it resolved to, not only by how it is spelled: a function or
`extern` a std capability module declares (std.fs, std.net, std.http,
std.os) reaches that capability whether it is called as `fs.file_exists(p)`,
through a std wrapper or from a module's body, in `__pure`, the effect tags
and `--emit=effects` alike. This is the determinism axis that complements the
capability (access-control) axis, a function can be capability-empty yet
impure (reads a clock handed to it), or hold `fs` yet be pure for fixed input.
`__pure` resolves at compile time, so it gates optimizations and library
features with zero runtime cost.
