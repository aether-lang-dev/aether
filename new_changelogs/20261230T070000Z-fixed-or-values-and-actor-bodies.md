- **The value an `or` gives is checked, and more of them fit.** In
  `f() or v`, `v` was not checked: a number given for a string compiled and
  read memory at that address, and other mismatches failed in the C compiler.
  Both forms, and `??`, now fit as a returned value does. A list, `[]` or
  `null` for a slice, a plain value for an optional and `null` for a string or
  a closure work in each, and a call that returns nothing is refused.
- **`return o ?? arr` no longer hands out a finished function's array.** A
  slice of the function's own array given by `??` or `or` was not seen to
  leave it, and the caller read what had run since. It is refused (E0900), as
  `return arr` is.
- **A statement in an actor's body is warned about** (W1012). Nothing runs
  there, so `println("ready")` was dropped without a word, and a handler that
  read a name bound there failed in the C compiler. That is now "Undefined
  variable".
- **A struct literal inside brackets in a condition parses.**
  `for p in [Pt { x: 1 }] {`, `if (Pt { x: 1 }).x == 1 {` and
  `if a[Pt { x: 1 }.x] == 2 {` were syntax errors.
- **`none as T?` compiles.** It gave C a cast to a struct.
- **A list in one arm and `none` in the other fits an optional slice.** `let o:
  int[]? = if c { [1, 2] } else { none }`, or a `match`, failed in the C
  compiler.
