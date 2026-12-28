- **A default argument may be written on any clause of a function.** Only the
  last clause's was read, so `f(0, b: int = 7)` beside `f(a: int, b: int)`
  refused `f(0)`. Where two clauses give different defaults the later one is
  used, as before, and the other is now a warning (W1009) (#4262).
- **A compiled package gives an export in several clauses the default a source
  build does.** Its catalog recorded the first clause's, so `pick(1)` could
  give one value from source and another from the library. Rebuild such a
  library to correct it.
- **A parameter with no written type takes its default's type.** It was an
  `int` when no call gave it one, so `f(a, b = 2.5)` read 2 and a string
  default was an error in the generated C. A default also widens a type the
  calls give, as another call does. A `none` default on a parameter that
  nothing types is refused with a message.
