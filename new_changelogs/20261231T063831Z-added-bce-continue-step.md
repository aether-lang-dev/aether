- **A `while` loop's bound survives an early step before `continue`.** In
  `while i < n { if c { i = i + 1; continue } ... v[i] ... i = i + 1 }`
  the index after the `if` is proven (found in ae3d): the early step is the
  loop's own stride and only `continue` follows it. A step with no
  `continue` after it, of another stride, or with an index between it and
  the `continue`, keeps the check.
