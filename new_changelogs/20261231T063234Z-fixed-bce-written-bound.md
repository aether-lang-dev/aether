- **The bounds prover no longer holds a bound fixed that `++` or `--`
  changes.** In `v = (p as int[])[0..n]; n++; for (i = 0; i < n; i++) {
  ... v[i] ... }` the parameter `n` counted as bound once, because `n++`
  is a unary node over the name rather than a node that carries it, so the
  loop's `v[i]` lost its check and read one element past the view. Such a
  write now counts as a binding (as `n += 1` and `n = n + 1` already did),
  and the check is kept.
