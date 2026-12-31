- **An address taken in a function no longer costs every bounds proof in
  it.** `peek(&o.inner)` through a pointer `o`, `&s[0]` of a slice's element
  and `&c` of an unrelated local each kept every check in the function
  (found in ae3d). An address now counts only against the local it points
  into, as a binding of it, for the whole function: the index, the slice,
  a bound or the struct a bound is read from still keeps its checks when
  its address is taken, wherever that happens.
