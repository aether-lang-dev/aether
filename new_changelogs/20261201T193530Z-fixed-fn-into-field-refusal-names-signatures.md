- **A function refused by a field, a store or a message field is named by
  its signature.** A named function of another signature given to a
  struct literal's function field was refused as "it cannot take a value
  of type int" (the function's result), a store into such a field as "Type
  mismatch in assignment", and a message field as "expected ..., got int".
  Each now says "expected fn(*Node, *Node) -> int, got fn(ptr, ptr) -> int"
  and what goes there, as a `let` does.
