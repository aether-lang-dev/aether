- **A name a tuple destructure binds in a branch can be read after it.** `if c
  { v, err = read() } else { v, err = cached() }` followed by `err` was
  "Undefined variable", where the same names bound plainly were not. So were a
  `switch`, a `match` and a `while`. A name bound as two types that share one
  variable is now the language's error at the binding, not a C error. (#4267)
- **A slice or a function value bound in one branch, and something else in the
  other.** `v = make([]int, 2)` beside `v = make([]float, 2)` was accepted and
  read the floats as ints; it is refused. `null` beside a function value and
  an array literal beside a slice, which reached the C compiler as errors, now
  work as they do in one block, and `null` or a pointer beside a slice, or a
  pointer beside a function value, is the language's error.
