- **A program's module-level `var` no longer makes a module's borrowed `ptr`
  parameter look kept (E0902).** With `var g: ptr = null` in the program, an
  imported module's `f(gp: ptr) -> int { g = gp as *S; return g.x }` was
  refused: "'gp' is a borrowed `ptr` parameter, stored in a module-level
  `var`, which outlives the call", though the module's `g` is its own local,
  as codegen already had it and the slice-ownership pass has had it since
  0.959.0. Renaming the program's var made the error go away. In a function
  (or a closure in one) merged from a module, E0902 now counts only the
  modules' own vars as places that outlive the call; a module that keeps a
  borrowed `ptr` in its own `var` is still refused.
