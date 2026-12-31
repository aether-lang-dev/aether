- **`int[] v = x` where a slice `v` is in scope stores into that `v`.** It is
  a store for a number, but a slice's was half taken for a new local: what
  `v` held leaked, and one in an inner block left the outer `v` empty once
  the block ended.
