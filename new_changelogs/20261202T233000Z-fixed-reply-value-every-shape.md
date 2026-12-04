- **A replied value is released once in every shape that uses it.** In
  0.965.0, `reply` of a value of any type (#3963) leaked in shapes its test
  did not cover: three or more names destructured straight from an ask kept
  every part but the first, a `*StringSeq` reply was retained twice, and an
  ask whose value nothing bound (a bare `b ? Get {}` statement, `_ = b ? Get
  {}`, a `string?` reply under `!`, `??`, a comparison or a `match`) was
  never released. Each is now released once; two names after an ask stay
  the reply and the reason no reply came, a tuple reply whole in the first.
  `_ = f()` of a `*StringSeq` stopped the compiler ("no ownership functions
  for StringSeq*") and now compiles, and a bare `f()` statement of one
  releases it. `reply Item { ... }` written bare in a module's actor did not
  compile, or built the program's own struct of that name; it now builds
  the module's struct `Item`.
