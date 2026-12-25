- **`s.len` on a string says what to write.** The error's help line was
  "ensure types are compatible". It now names `string.length(s)` and its
  import, for `.length`, `.size` and `.count` too, and any field read from
  an `int`, a `float` or a `bool` is told that the type has none (#3924).
