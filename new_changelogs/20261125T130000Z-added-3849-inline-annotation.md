- **`@inline`: a function the C compiler inlines at every call site
  (#3849).** Written before a function definition, at the top level or in a
  module, it emits the function `static` with `inline` and
  `__attribute__((always_inline))` under GCC and Clang (`__forceinline`
  under MSVC), prototype and definition alike, so it is inlined at every
  -O level, -O0 included, whatever the compiler's heuristics would decide.
  It is a flag of its own on the function and stacks with `@pure`,
  `@no_fs`, `@no_net`, `@no_os`, `@c_callback` and `@quotable`, in either
  order. A function that keeps an external symbol (a program's own
  function, a `@c_callback`, an `--emit=lib` export) keeps it, with its name,
  linkage and ABI: its body is an always-inline function of its own, which
  the calls in the unit take in, and the external definition calls it. Its
  address can still be taken. Refused with a compile error that says why: a
  function that calls itself or reaches itself through `@inline` calls, one
  written as several clauses, a variadic one, one holding a `try`, `main`,
  an extern, a builder function, an actor, and a call into an `@inline`
  function of a module imported at `@target("avx2")` from outside that copy
  (C does not inline AVX2 code into code compiled without it). Inside one
  copy, and from the copy into the build's own `@inline` helpers, it
  inlines. An interpreter's dispatch loop in an `@inline` function lowers to
  its plain `switch`, not the computed goto C cannot inline. Ownership is
  untouched: where code is emitted changes, not what it owns. Artifacts
  (`.aea`) carry the flag, format 6. A bench-core pair,
  `inline_gather_call` and `inline_gather_inline`, measures a lane-heavy
  helper called from a loop, without and with it.
