- **`==` on two arrays, slices, structs, tuples or sums is a compile error.**
  Two fixed-size arrays compared their addresses, so equal ones were never
  equal; the rest stopped in the C compiler. Compare the elements or fields,
  or use `@derive(eq)` on a struct.
