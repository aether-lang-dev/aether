- **`total([1, 2][..])` compiles.** An array literal sliced right in a
  call's argument was emitted as a bare brace list, which C accepts only as
  an initializer, so gcc refused the program. It is now a compound literal,
  as an array literal already was everywhere else a slice is taken.
