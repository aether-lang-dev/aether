- **A function with no written result, passed only as a value, takes the
  slot's types.** `twice(v) { return v * 2 }` given to a
  `fn(long) -> long` was built as `int twice(int v)` and failed in gcc
  against the slot's `int64_t (*)(int64_t)`: with its result not inferred
  yet, the argument rule did not judge it at all, so its parameter never
  took the slot's type. It is judged by its parameters now, takes the
  slot's parameter types, and its result is the slot's (#3910).
