- **A function with no written result takes the slot's result even when a
  return is a literal.** `clampy(v) { if v > 100 { return 100 }; return v }`
  given to a `fn(long) -> long` was refused as `fn(unknown) -> int`: the
  literal made its inferred result `int`, a guess from a body over a
  parameter with no type. Such a result is no result yet, and the slot
  gives it. A later slot of another signature names the types the function
  was given (`got fn(long) -> long`, not `fn(long) -> unknown`) (#3910).
