- **A module's local slice no longer lands on the program's `var` of the
  same name.** In a function merged from a module (a glob import as much as
  a named one), `out = make([]int, 0)` was taken by the slice-ownership pass
  for a store to the importing program's `var out: int[]`: it released what
  the program's var held and the program crashed. A closure's body, emitted
  after every function, read the name as the program's too, and pushed onto
  its slice. Both now follow the rule codegen already kept for a function's
  own body: the program's globals are not in a module's scope.
