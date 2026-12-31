- **A loop counting down is proven.** `for (i = v.len - 1; i >= 0; i--)`
  proves `v[i]` (found in ae3d), and so does a literal start into a fixed
  array or `n - 1` for a view made with `n`, with `i--`, `i -= c` or
  `i = i - c`. A start at `v.len`, an offset past the start, or a body that
  changes `i` keeps the check.
