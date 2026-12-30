- **Floats are written 4 to 8 times faster** in `${x}`,
  `string.from_float` and JSON, with the same text. On Windows a JSON number
  such as `7.65` took 550 ns and takes 66, an interpolated one 341 and 77.
  The digits are computed exactly in 128-bit integers, and a value too close
  to halfway between two texts still goes to the C library. (#3844)
