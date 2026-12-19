- **Bounds proofs from constants, multi-index guards and `requires`.**
  A loop limit or index written with a `const`, an enum member or
  arithmetic over them now proves a fixed-array access as a literal
  does: `while i < NMAX` over a `uint32[NMAX]` struct field, and
  `v[NMAX - 1]`. ECC's limb loops are written this way and kept every
  check. One guard can now bound several indexes, in any order and
  beside other tests (`if i >= 0 && i < xs.len && j >= 0 && j < xs.len`),
  as can the rejecting form before a return. An enforced `requires`
  now bounds an index for the whole body, not only for a body that is a
  single return, so a ChaCha-style quarter-round can be `@checkfree`.
  Across the `std.cryptography` and `std.bignum` tests, the proven share
  of bounds checks rises from 17% to 20%.
