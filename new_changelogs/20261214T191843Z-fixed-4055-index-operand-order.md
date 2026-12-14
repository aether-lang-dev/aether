- **An index's slice is read before its index, on every C compiler
  (#4055).** The slice and the index were two arguments of one C call, so
  `(w.data as int[])[push(&w)] = v` read `w.data` after the push on GCC and
  before it on Clang. The slice an element read or an assignment's target
  indexes is now an operand evaluated left to right like any other, an
  argument `&w` counts as handing `w` by reference, and a slice read ahead
  of a call that may store into its place holds a reference of its own for
  the statement, so the store cannot free the buffer under it.
