- **A string compared with a number or a bool is a type error.** A string
  is a pointer in C, so `r.number == 1` (a `string` field) compared the
  pointer with 1: it type-checked, built and was never true, and only gcc
  warned. `s < 3` passed the checker and stopped in the C compiler. Each
  is E0200 at the operator now, with a help naming the two ways to compare:
  with a string literal, or with the number `string.to_int` reads.
  `s == 0` and `s != 0`, a literal 0 as C's null pointer constant, stay a
  null test, as `s == null` is (#4151).
