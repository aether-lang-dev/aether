- **`ae check --bce-lines` and `ae build --bce-lines` report bounds checks
  by source line.** See which array, slice and string checks Aether keeps
  or proves away as it emits C, and where it indexes an unbounded view.
  The report goes to stderr and is also available directly from `aetherc`.
  Aether now omits proven checks in simple integer loops and guarded
  accesses, including fixed-array offsets in the SHA-2 message schedule.
