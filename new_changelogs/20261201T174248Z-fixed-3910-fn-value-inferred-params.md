- **A function passed only as a value takes its untyped parameters' types
  from the slot it goes into.** A parameter left to inference was typed
  from the function's calls alone, so `inc(v) -> int` given to a
  `fn(int) -> int` and never called by name kept an unknown parameter: the
  compiler warned "unresolved type in codegen, defaulting to int", and
  given to a `fn(long) -> long` it was built with an `int` parameter the
  slot called with a long. Such a parameter now takes the slot's type at an
  argument, a binding, a field, a store and a result, as a call's argument
  gives one (#3910).
