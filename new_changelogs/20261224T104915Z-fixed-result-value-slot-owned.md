- **`return v` from a `-> T!` function owns its value.** The one-value
  return emitted the value bare where `return v, ""` takes a reference of
  its own, so a struct or sum holding a slice was released by both the
  caller and its owner: a use after free, silent without a sanitizer. A
  variant returned where `T` is a sum did not compile. Both now build the
  value slot as the two-value form does.
