- **A library exports functions that return a fixed array.** `three(n: int)
  -> int[3]` was left out of an `--emit=lib` library with a warning, so an
  importer had no such function. It crosses now, alone or in a tuple, with
  any element type a parameter's array may have, and an `--emit=csrc` header
  declares the struct a C caller gets it in (#4258).
