- **`for (long i = 0; i < n; i++)` parses.** A C-style `for` took a typed
  counter only for `int`, `string`, `float`, `bool` and `byte`; `long`,
  `uint64` and `duration` were parse errors, and a type spelled as a name
  (`uint32 i = 0`) read as an expression. Every number type a declaration
  takes now works there.
