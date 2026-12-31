- **A view of a borrowed parameter takes no reference.** A local only ever
  given views of slice parameters the function borrows, such as
  `r = v[i..i + 8]` in a loop, borrows as the parameter does: no
  `aether_slice_copy`, journal entry or release on each turn. On a loop of
  three-element records (found in ae3d) that went from 1150 to 933 ns per
  1000 records on Apple M-series, against 979 for indexing `v` in place. A
  move out of the local (return, field, tuple, closure) still copies.
