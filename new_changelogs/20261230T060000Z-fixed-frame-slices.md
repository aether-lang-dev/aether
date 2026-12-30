- **A slice an actor keeps or replies with no longer views a finished
  handler.** `xs = [1, 2, 3]` into a `T[]` state, or an array of the handler's
  own stored in one or replied, left a view of the stack: the next message read
  whatever had run since. A state, a reply and a module-level `var` written
  from a handler now get a copy of the elements, also in a struct, a tuple, an
  optional or a slice of slices. A literal in a message is the message's own,
  and a list of elements works as a state's first value (it was refused). An
  array sent by name with `!` stays a shared view, with a new warning (W1011)
  where the sender's frame can end before the actor reads it. (#4294)
- **Each message holds a list of its own.** Every send of `Put { data: [1, 2,
  3] }` shared one static array, so what a receiver wrote to it showed in the
  next message, and `[i, 2]` there did not compile. A send of a list of
  constants now allocates.
- **An array literal lasts as long as the slice it is given to.**
  `rows.push([i])` in a loop gave every row the last one's elements, and a
  slice bound to a literal in an inner block could read storage reused since.
  Such a literal is now a buffer the place holds. One in a `match` arm, or in
  the store of an optional or a struct, no longer ends before the place that
  took it. The strings a literal makes
  (`f([name(i)])`, `H { names: [name(i)] }`) are released: each was leaked.
- **Slices fit more places as written.** An array or a literal goes into an
  optional slice (`o = [3, 4]` on an `int[]?`), and an array named in a message
  field arrives with its length, not 0. `w = u` after `u = [2, 5]` on a slice
  `u` is a slice; it was typed `ptr`.
