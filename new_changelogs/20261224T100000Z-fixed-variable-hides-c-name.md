- **A parameter or local no longer hides a function or constant that has its
  name in the generated C.** `wrap(at: float, floor: float)` calling
  `math.floor(at)` did not compile when the program declared an
  `extern floor`. Beside a parameter `geo_LIMIT`, `geo.LIMIT` compiled and
  read the parameter. The same held for a module's functions and vars, an
  enum's members and an `@extern`'s C symbol (#4200).
- **`math.floor` calls `std.math` in a program that declares its own
  `extern floor`.** It called the program's extern. So did any qualified call
  of a module function declared with `@extern("symbol")` beside an `extern`
  of the same short name (#4200).
