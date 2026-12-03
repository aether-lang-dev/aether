- **`__pure` judges a module's function, and a name of no function is an
  error.** `__pure(mod.f)` did not parse, and a module function named any
  other way (selectively imported, or bare in its own module) folded to
  `false`: the fold looked the name up as written, where the merged program
  holds `mod_f`. `__pure(nosuch)` folded to `false` with no diagnostic. The
  query now names the function as a call to it is named (qualified,
  aliased, selective, a module's own), the merge renaming it with every
  other reference, and judges it by the same scan as the program's own; a
  name that resolves to no function is an error naming it, with "did you
  mean" where one is close (#3952).
