- **A name a tuple destructure binds in a branch can be read after it.** `if c
  { v, err = read() } else { v, err = cached() }` followed by `err` was
  "Undefined variable", where the same names bound plainly were not. So were a
  `switch`, a `match` and a `while`. A name bound as two types that share one
  variable is now the language's error at the binding, not a C error. (#4267)
