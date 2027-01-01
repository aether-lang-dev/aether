- **A `match` used in place holds the slice its arm gives.** In
  `sum(match k { 0 -> { let r = rows(3)  r } _ -> keep })` the arm's own slice
  was released with the arm's block, so `sum` read freed memory and gave a
  wrong number without a word. A slice of a fixed array of the arm was read
  after its block (#4305), and a call given as an arm without a block
  (`0 -> rows(3)`) leaked. The statement now holds what the arm gives, and
  releases it.
- **A `match` in a branch of an `if`, in a list, in a tuple or beside other
  arguments owns its value too** (#4305): `total(if b { match k { ... } } else
  { r })` released a struct twice, `two(a, match k { ... })` read an `a` the
  arm had replaced, and a struct holding a slice of the arm's own array was
  read after the arm. `[match k { 0 -> { let r = row(3)  r } .. }, row(2)]`
  compiles.
- **Arms that bind one name release it** (#4305): `match b { true -> { let r =
  rows(1)  r } _ -> { let r = rows(2)  r } }` leaked the slice on every run.
- **An arm's own list keeps its elements** (#4305): `join(match k { 0 -> { let
  w: string[] = ["a${n}", "b"]  w } .. })` read released strings.
- **A slice an arm gives an optional is taken** (#4305): `let o: int[]? = match
  b { true -> { let r = rows(3)  r } _ -> none }` corrupted the heap, and
  `return match ..` of a struct that owns something leaked it.
- **A string, a struct or an optional read before an argument that replaces it
  is the one that was read** (#4305): `f(row, set(&row))` and `f(name, match b
  { true -> { name = "x"  1 } .. })` read memory the store had released, and
  so did a message's fields (`w ! Go { r: row, k: set(&row) }`, `try_send`) and
  a destructured tuple's parts (`let p, q = (row, set(&row))`), which are now
  read in the order written too. Slices were held already.
- **An `if`, an `or`, a `??` or an ask viewed or read in place releases the
  slice it made** (#4305): `(if b { rows(3) } else { keep }).len` and
  `let s = (o ?? rows(4))[1..3]` leaked it on every run.
- **`xs[lo..hi]` evaluates the slice, `lo` and `hi` in the order written.**
  With calls for both bounds the C compiler chose, and GCC ran `hi` first and
  a call giving the slice last; a call in a bound that replaced the slice could
  leave it reading the new one.
- **`(match k { ... }).len` compiles when the first arm ends in a name of its
  own block**; an interpolation of it was refused as having no type.
- A `match` inside a tuple, a slice literal, a consuming `append` or a
  `try_send` field compiles without GNU statement expressions (#4305).
