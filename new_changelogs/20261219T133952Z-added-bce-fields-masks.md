- **Bounds proofs for slice fields, minimum lengths, masks and modulo.**
  `b.data[i]` under a guard or loop on `b.data.len` is proven when `b`
  is a struct-value parameter whose fields the function does not write
  (element writes are fine) and `b.data` is only indexed or read for
  `.len`. `requires out.len >= N` (or a rejecting `if out.len < N`)
  proves constant indexes below N. `x & M` with a constant `M >= 0` is
  in `0..M` for any `x`; `x % N` is in `0..N-1` once `x >= 0` is known
  (`requires x >= 0` or a rejecting guard, now kept as a lower bound
  alone). These close G2, G5 and G6 of aether-lang-dev/ae3d#1607.
