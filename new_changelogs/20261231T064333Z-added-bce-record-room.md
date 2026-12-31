- **Room for a record proves the record.** After a rejecting
  `if x < 0 || x > v.len - 8 { return }` (the same test as
  `x >= v.len - 7`, now read as such, as `x <= v.len - 8` is in an `if`),
  `v[x]` through `v[x + 7]` need no check, and the record `v[x..x + 8]` is
  made with no range test: a slice of a slice is proven when its start is
  at least 0 and its last element is a proven index (found in ae3d).
  `x + 7 >= v.len`, which can wrap, still keeps its checks.
