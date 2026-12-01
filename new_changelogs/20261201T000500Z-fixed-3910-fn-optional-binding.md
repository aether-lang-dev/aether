- **A named function binds to an optional function pointer as it passes
  to one.** `let cb: fn(int)? = bump` was refused ("Type mismatch in
  variable initialization"), with or without `-> void`, though `bump`
  passed to a `fn(int)?` parameter: the binding compared it by
  `is_type_compatible`, where no result and `void` differ, and saw no
  function pointer inside the optional. A binding, a re-bind, a field, a
  store and a result now judge a named function by the argument's rule, its
  signature, and take it into an optional as the pointer it holds; `return
  bump` from a `-> fn(int)?` function, which reached C as a closure, is the
  function's address. A function of another parameter type or count is
  refused at each, naming both signatures (#3910).
