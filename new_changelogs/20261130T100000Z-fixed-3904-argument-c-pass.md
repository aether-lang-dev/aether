- **An argument the generated C cannot pass is refused by the type
  checker.** A struct into an `int`, a `long` into a `ptr` or a `ptr` into a
  `long`, an enum into a `string`, a closure or a slice into a number, a
  number into a tuple, a `fn` or a sum, a `ptr` wrapped into an `int?`, and
  the other pairs C has no conversion for type-checked and then failed in
  the C compiler ("incompatible type for argument"). Every argument now
  meets one rule: the parameter takes it as a binding of its type would, or
  the C passes it (numbers into numbers, pointers into a bare `ptr` and
  back, a pointer into a bool), a distinct type, a bitstruct or a bit_set
  never without its `as`. It is "Argument 1 'v' of 'f': expected int, got
  P". Every conversion C does and Aether allowed still compiles.
