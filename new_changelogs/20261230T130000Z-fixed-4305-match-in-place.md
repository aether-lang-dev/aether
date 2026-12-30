- **A `match` used in place holds the slice its arm gives.** In
  `sum(match k { 0 -> { let r = rows(3)  r } _ -> keep })` the arm's own slice
  was released with the arm's block, so `sum` read freed memory and gave a
  wrong number without a word. A slice of a fixed array of the arm was read
  after its block (#4305), and a call given as an arm without a block
  (`0 -> rows(3)`) leaked. The statement now holds what the arm gives, and
  releases it.
- **`(match k { ... }).len` compiles when the first arm ends in a name of its
  own block**; an interpolation of it was refused as having no type.
