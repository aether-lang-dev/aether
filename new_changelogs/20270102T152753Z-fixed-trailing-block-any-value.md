- **A plain function's trailing block runs whatever the function returns.** A
  call returning a struct, a tuple, an optional, a sum, an array or a closure
  did not compile with a block, and the block of a call stored in a string
  field or an actor's state was left out without a word.
- **Builder calls no longer leak what their arguments own.** `q = build(mk(1))
  { ... }` kept the struct, and an argument that left the function (`two(s(),
  f()!) { ... }`) left the earlier arguments and the builder's config behind.
