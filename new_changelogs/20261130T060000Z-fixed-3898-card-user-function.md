- **A function, module function or local named `card` can be called.**
  The parser took every `card(` for the bit_set cardinality built-in, so a
  program's own `card(a, b)` did not parse ("Expected RIGHT_PAREN, got
  COMMA"), a one-argument `card(n)` was checked as the built-in ("card()
  requires a bit_set argument"), and a module defining `card` broke the
  same way. A `card(...)` call now names whatever `card` is in scope, and is
  the built-in only when there is none; its diagnostics then say what it
  takes (one bit_set) and that declaring or importing a `card` calls your
  own.
