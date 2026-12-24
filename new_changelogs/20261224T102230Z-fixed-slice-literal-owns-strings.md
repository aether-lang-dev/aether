- **A slice literal bound to a local owns its strings.** `let a: string[] =
  ["a ${i}", "b"]` leaked the fresh string: the literal's hidden array took
  no reference to its elements and released none, though a store through
  the slice released the element it replaced. Its elements are now taken as
  a fixed-size array's are and released at the end of the scope; so are a
  `string?[]` literal's. A slice literal written inside a loop body or as an
  argument is not covered yet.
