- **A function, module function or local named `card` can be called.**
  The parser took every `card(` for the bit_set cardinality built-in, so a
  program's own `card(a, b)` did not parse ("Expected RIGHT_PAREN, got
  COMMA"), a one-argument `card(n)` was checked as the built-in ("card()
  requires a bit_set argument"), and a module defining `card` broke the
  same way. `card` is now a builtin function, as `free` is: a `card` in
  scope shadows it by the rules any name follows, and a `card(...)` call is
  the built-in only when there is none; its diagnostics then say what it
  takes (one bit_set) and that declaring or importing a `card` calls your
  own. A local `card` hoisted out of a branch or loop body does not hide it
  before its binding, one bound in a branch or loop body still hides it
  after that body ("'card' is a local here, which hides the function
  'card'"), and a module's `card(s)` beside a program's `card` is the
  built-in for `__pure` and for an inferred result type too.
