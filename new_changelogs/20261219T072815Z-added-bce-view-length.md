- **Bounds proofs for views of a known length.** A view made with an
  explicit end, `s = (p as T[])[0..n]`, now has length `n` for the
  prover: a guard or loop bounding an index by that same `n` proves
  `s[i]`, where `n` is a constant, a parameter, or a field of a
  struct-value parameter nothing writes (`b.count`). `c = (p as
  f32[])[0..16]` proves `c[15]`. A rejecting guard (`if i < 0 || i >=
  n { return ... }`) at the top of a function body now bounds every
  later statement, not only a return right after it. This is the shape
  ae3d's shaderlib accessors and generated kernels can move to
  (aether-lang-dev/ae3d#1607). `@checkfree` no longer rejects the slice
  ownership pass's own intrinsics: a local copy of a slice (`ys = xs`)
  failed with "cannot verify call to '__slice_copy'".
