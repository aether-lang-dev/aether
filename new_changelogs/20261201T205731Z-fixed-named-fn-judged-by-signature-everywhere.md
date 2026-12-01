- **A named function goes into a function slot by its signature at every
  place, a typed pointer result included.** A function's name types as its
  result, and a struct literal's field, a store and a message's field
  judged it by that first: a function returning `ptr` went where a
  `fn(int) -> int` goes, and a message field built clean and was called
  with the wrong arguments. A `*T` result where the slot returns `ptr`
  (`pick(a: *Node) -> *Node` into a `fn(ptr) -> ptr`), which 0.958 bound
  to a local and returned, was refused. Each place now judges a named
  function by its parameters and result, a `*T` part fitting where the
  slot's is `ptr` and not the reverse, and casts its address to the slot's
  pointer type, so the C compiles with `-Wall -Werror`.
