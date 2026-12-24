- **`uint8[][] rows = []` declares a local.** The parser took a type with more
  than one pair of brackets for an expression, and only `let rows: uint8[][] =
  []` worked (#4193).
