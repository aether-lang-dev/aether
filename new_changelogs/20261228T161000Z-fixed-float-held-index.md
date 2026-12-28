- **An index whose name is a float elsewhere in the function compiles.** With
  `b` bound to a float in one branch or loop body and to an `int` in another,
  `xs[b]` in the second could fail in the C compiler with "array subscript is
  not an integer". The index is converted now. `%`, the bit operators, `~`
  and `switch` on such a local also failed in C: they are an Aether error
  that names the variable (#4248).
