- **`__pure(f)` is a bool constant again in a condition and a `const`.**
  Since its fold moved after type checking (#3900), the checker met the
  query itself and typed it nothing: a bare `if __pure(add)` was refused
  as "If condition must be boolean" and `const P = __pure(add)` as "const
  initializer must be a compile-time constant expression". It is typed
  `bool` and taken as a constant there now.
