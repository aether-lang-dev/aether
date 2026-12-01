- **A module constant named only in another constant's initializer gets no
  static.** The C writes a scalar or string constant a file-scope
  initializer names as its value, so with `const BASE = 10` and
  `const DERIVED = BASE + 1`, a library or program using only `DERIVED`
  still defined a `static const` for `BASE` that nothing referenced, and
  `gcc -Wall -Werror` failed (#3892's own example; an aliased use,
  `const T2 = kc.A1 * 2`, did the same). Such a constant now keeps its
  declaration, which the C reads its value from, and gets no static (#3892).
