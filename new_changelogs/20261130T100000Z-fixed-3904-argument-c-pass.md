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
  P". Every conversion C does and Aether allowed still compiles. A tuple is
  no longer taken for any other tuple (a `(string, int)` where a `(int,
  int)` goes, as an argument or a binding); `null` goes only where it means
  something (a pointer, a string, a closure, a slice, an optional of one);
  a function goes where a call through the parameter calls it right, a
  parameter whose type is inferred not judged, into an optional slot as
  into its inner type (a `-> void` function into a `fn(int)?` compiles, a
  closure of another signature into a `fn(@keep ptr, float)?` is refused),
  a closure literal by the parameters it writes. A C ABI alias is its own C
  type: an `int8_t` part or parameter no longer goes where an `int` one
  does. A tuple literal is emitted as the slot's tuple, so `(null, 2)` goes
  where a `(*P, int)` goes. A bit_set's word crosses with `as`: `s as
  uint64`, `w as bit_set[E]`.
