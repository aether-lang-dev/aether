- **`-> Doc[]?` is accepted as a return type for a struct `Doc`.** After a
  struct name and `[]`, only `{`, `requires` or `ensures` marked a typed
  return, so the `?` sent the signature to the expression-body path
  ("Expected actor, struct, function, or main"). A further `[]` and a `?` or
  `!` suffix are now part of the type; `-> xs[k]` and `-> opt(k)!` bodies
  are still expressions. Regression test:
  `tests/regression/test_return_type_slice_optional.ae`.
