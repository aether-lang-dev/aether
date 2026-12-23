- **A closure returning an optional local no longer hands back freed
  memory.** `take(|| { let r: string? = none; r = "abc ${n}"; return r })`
  gave its caller a string the closure had already released (garbage on
  output; ASan: heap-use-after-free), and an `int[]?` local the same. A
  function's `return r` takes a reference of its own for the caller; a
  closure's body was lowered without a result type, so it did not. An
  optional result is now the caller's as a function's is. Regression test:
  `tests/regression/test_closure_optional_result.ae`.
