- **An integer in one body is an integer there, though another body binds the
  name to a float.** After `b = 7` in such a body `b / 2` printed 3 and `half =
  b / 2` stored 3.5, and which of the two a name bound from it became depended
  on which body was written first. Every read is now the integer, and `%`,
  `&`, `|`, `^`, `<<`, `>>`, `~` and `switch`, which were refused, work. A
  program that relied on the 3.5 writes `b / 2.0` (#4252).
