- **An array literal kept in its block compiles where `memcpy` is a macro.**
  The storage an array literal is copied into (#4294) was filled with
  `memcpy(t, (int[2]){7, 8}, sizeof(t))`; FreeBSD's C library defines
  `memcpy` as a function-like macro, and the comma between the elements
  split its arguments, so every program with such a literal failed to
  compile there ("too many arguments provided to function-like macro
  invocation"). The compound literal now has brackets of its own.
