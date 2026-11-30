- **An argument of the wrong type where a bit_set goes is refused by the
  type checker.** A struct, an int or another enum's bit_set passed to a
  bit_set parameter (or a bit_set passed to an int or struct parameter)
  type-checked, and either failed in the C compiler ("incompatible type for
  argument") or, for an int, compiled with the int taken as the set's word.
  The method-call form `p().helper()`, which falls back to the plain call
  `helper(p())`, hid it best. It is now "Argument 1 's' of 'helper':
  expected bit_set[Suit], got P; a bit_set takes and gives only a bit_set
  over the same enum", as a binding already said.
