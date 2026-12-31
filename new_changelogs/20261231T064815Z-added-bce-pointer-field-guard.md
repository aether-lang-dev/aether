- **A pointer's slice field guarded just before its index is proven.**
  `if i < 0 || i >= b.view.len { return }` then `return b.view[i]`, for
  `b: *Box`, needs no check when nothing from the guard's condition to the
  index runs code or stores (found in ae3d). A call or a store in that
  stretch, which could change the field through another path to the
  struct, keeps the check.
