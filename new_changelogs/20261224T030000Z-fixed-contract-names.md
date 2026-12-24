- **A parameter or local named like a top-level constant is no longer read as
  the constant by the compile-time checks.** With `const OK = true`, a
  function whose parameter `OK` decided an `if` could miss a `return` and
  compile, and `requires` clauses on such a parameter refused correct calls.
  With `const result`, an `ensures` checked the constant and not the value
  returned (#4195).
- **A violated contract names constants and functions as they were written**,
  `n < CAP` and not `n < ae_const_CAP`, `limits.cube` and not `limits_cube`
  (#4194).
