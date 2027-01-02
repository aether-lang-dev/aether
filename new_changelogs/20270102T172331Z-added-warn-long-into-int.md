- **Warning W1016: a `long` given to an `int` parameter.** The parameter keeps
  the low 32 bits, which nothing said: `math.clamp_int(v, 0, 255)` cut a long
  `v` before it was clamped. Write `v as int` where the value is known to fit.
