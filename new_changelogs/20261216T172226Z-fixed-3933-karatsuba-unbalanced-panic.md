- **`bignum.multiply` no longer panics on unbalanced operands.** Karatsuba
  splits at half the longer operand; when the shorter one had no high half,
  the middle and high partial products were added at their allocated length
  rather than their value's and ran past the result, so multiplying a
  2048-bit number by a 4096-bit one panicked with "slice index 192 out of
  range" (#3933).
