- **A list literal beside a slice is a slice, whichever comes first** (#4309):
  `let x = match k { 0 -> [1, 2, 3] _ -> rows(2) }`, and the same with `if`,
  failed in the C compiler.
