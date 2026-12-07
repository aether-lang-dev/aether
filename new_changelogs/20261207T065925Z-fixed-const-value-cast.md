- **A value cast of a constant is a constant.** `const NONE = 0 as Handle`
  was refused as if it were a function call, so a distinct type had no way to
  name its zero (a typed `const NONE: Handle = 0` is refused too, as a raw
  `int` does not initialise a distinct type). `0 as Handle`, `3 as Dir` and
  `2.75 as int` are now `const` initializers, as `sizeof` is.
  `tests/syntax/test_const_value_cast.ae`.
