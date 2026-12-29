- **A library exports functions that take a fixed array.** `at: float[4]` in
  an exported signature left the function out of an `--emit=lib` library with
  a warning, so a program that linked the library could not call it. It now
  crosses as a C array parameter, for numbers, vectors, structs, strings and
  the other types that cross on their own, and a package's builder may take
  one too (#4247).
- **The `--emit=csrc` header compiles by itself.** It used `size_t`,
  `AetherValue` and the four-lane 64-bit vectors without declaring them, so a
  C file that included nothing else before it failed to build.
