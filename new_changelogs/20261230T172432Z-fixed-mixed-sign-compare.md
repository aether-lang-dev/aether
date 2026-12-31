- **A signed integer compared with an unsigned one compares their values.**
  The comparison went to C as written, and C's usual arithmetic conversions
  turn the signed operand into the unsigned type first: a `uint64` 3 was not
  greater than a `long` -5, an `int` -1 was not less than a `uint32`
  4000000000, and a `uint64` holding 2^64-1 equalled an `int` -1, with no
  diagnostic. Code that holds a count read from its input in a `uint64` and
  compares it with a signed remainder got the wrong answer exactly when the
  remainder was negative. An `int` beside a `uint32`, and an `int` or `long`
  beside a `uint64`, now compare by value (each operand evaluated once); a
  `long` beside a `uint32` was right already. A constant on either side
  at or above zero still takes the other side's type, as in C, so a bit
  pattern written as a wide hex literal (`get_le64(b, 0) !=
  0xFFFFFFFFFFFFFFFF`) still compares bits. A negative constant beside a
  `uint32` or `uint64` (`u > -1`, `w == -1`) is now a compile error: C read
  it as a bit pattern while a variable holding -1 compares by value, so one
  expression had two answers, and either is a bug in the program.
