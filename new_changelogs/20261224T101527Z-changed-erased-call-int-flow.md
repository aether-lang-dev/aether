- **An erased call's untyped result can't go where a pointer goes.** `r =
  call(f)` through an erased `fn` binds an int (with a warning). Returned
  from a function that gives a `ptr`, a string, a struct, an array or an
  optional, or passed to a parameter of a pointer type other than a plain
  `ptr` (a string, a `*Struct`, an array, an optional), it was the low half
  of a pointer and the program crashed somewhere unrelated, or worked only
  while the address fitted in 32 bits. That use is now a compile error at
  the use, saying to write `let r: string = call(...)` (or the type meant).
  An int given to a plain `ptr` parameter (a list of ints) is unchanged.
