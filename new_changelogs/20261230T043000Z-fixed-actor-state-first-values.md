- **An actor's state field takes the first value a variable of its type
  takes.** `state v: int[] = []`, `state cb: fn(int) -> int = double` with a
  call of `cb(3)`, and a sum given one of its variants were refused or failed
  in the C compiler. The type-first forms `state *Box b`, `state Box? b`,
  `state geo.Box b` and `state Box[][] rows` are read as a local's are.
- **A narrowed state field is read from its actor.** `if last != none {
  last.n }` and a `match` on a sum in state did not compile in a handler.
