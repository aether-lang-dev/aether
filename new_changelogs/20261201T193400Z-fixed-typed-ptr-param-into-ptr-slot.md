- **A function over typed pointers goes where a function type's
  parameters are `ptr`, at every place.** A comparator
  `cmp_nodes(a: *Node, b: *Node) -> int` bound to a
  `fn(ptr, ptr) -> int` local or returned as one compiled on 0.958, but an
  argument was refused and a struct field store failed in gcc; #3910's
  signature rule refused the binding and the result too. It is taken at an
  argument, a `let`, a result, a struct literal's field, a store and a
  message's field, and the compiler casts the function's address to the
  slot's pointer type. A function over `ptr` where the slot passes `*T`
  stays refused.
