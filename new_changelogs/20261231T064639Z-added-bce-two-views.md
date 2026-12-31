- **Two views with one count share a bound.** With
  `v = (p as T[])[0..n]` and `w = (q as T[])[0..n]`, a loop on `i < v.len`
  proves `w[i]` as well as `v[i]` (found in ae3d). A second view made with
  another count, or a shorter one, keeps its check.
