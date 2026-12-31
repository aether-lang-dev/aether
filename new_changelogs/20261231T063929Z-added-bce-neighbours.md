- **The element before and the element after are proven.** A loop from 1
  proves `v[i - 1]`, and a loop to `v.len - 1` (or to `n - 1` for a view
  made with `n`) proves `v[i + 1]` (found in ae3d). `v[i - 1]` from 0 and
  `v[i + 2]` keep their checks.
