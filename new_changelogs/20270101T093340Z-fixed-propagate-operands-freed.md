- **`f(g(), h()!)` no longer leaks what `g` returned when `h` fails.** `!`
  left the function with the operands evaluated before it still held in
  temporaries nothing released: a string, a slice, or a struct, array,
  optional or closure a `!` had unwrapped. Each is now given back on that
  exit.
