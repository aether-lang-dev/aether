- **A local bound once bounds a view and a loop, as a parameter does.**
  `n = k + 1; v = (p as T[])[0..n]; for (i = 0; i < n; i++) { ... v[i] }`
  needs no check on `v[i]` (found in ae3d, the commonest kept check there):
  the local's one declaration comes before the view and the loop, in a
  block around them, and nothing captures it, takes its address or writes
  it again.
