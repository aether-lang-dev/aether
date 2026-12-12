- **A library records a default written as arithmetic, or `null`.** A
  parameter's default reached a binary import only as a literal, so
  `cost: float = 0.0 - 1.0`, `steps: int = 2 * 3 + 1` and
  `update: fn(int) -> int = null` were left out of the library's catalog and
  an importer had to pass the argument (E0200, "has no default" or "expects
  3 arguments"). A default of `+ - * /` over number literals is recorded as
  its value (`-1.0`, `7`), checked for overflow and division by zero, and
  `null` is recorded for a pointer, function or actor-reference parameter.
  Ae3D's `motion.hit` and `engine.script` carry such defaults: 23 of the 27
  suites they kept from building against `libae3d` now do.
