- **An erased call's untyped result can't go where a pointer goes.** `r =
  call(f)` through an erased `fn` binds an int (with a warning). Returned
  from a function that gives a `ptr`, a struct, an array or an optional, or
  passed to such a parameter, it was the low half of a pointer, and the
  program crashed somewhere unrelated. That use is now a compile error at
  the use, saying to write `let r: ptr = call(...)`. Uses as an int, and
  typed bindings, are unchanged.
