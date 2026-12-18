- **`ae check --bce-lines` and `ae build --bce-lines` report bounds checks
  by source line.** See which array, slice and string checks Aether keeps
  or proves away as it emits C, and where it indexes an unbounded view.
  The report goes to stderr and is also available directly from `aetherc`.
  Aether now omits proven checks in simple integer loops and guarded
  accesses, including fixed-array offsets in the SHA-2 message schedule.
  Nested loops can combine index bounds, step through fixed arrays by a
  positive constant stride and visit complete groups in a slice.
  Indexing a subrange such as `xs[2..5][i]` can omit the element check
  when a loop or guard proves the index fits. The range check remains.
  Add `@checkfree` to a function to reject surviving bounds checks and
  unchecked indexing there and in its synchronous callees. Both `ae check`
  and `ae build` report the call chain and reject calls they cannot verify.
