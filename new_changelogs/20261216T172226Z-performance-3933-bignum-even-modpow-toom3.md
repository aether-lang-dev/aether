- **`bignum.mod_pow` is faster for an even modulus, and `multiply` for very
  large operands.** An even modulus `q * 2^t` runs Montgomery on `q` and joins
  the part mod `2^t` by CRT, where it used a division per step: 1.35x at
  1024 bits and 1.5x at 512, the speed an odd modulus already had. (Barrett
  reduction, the issue's suggestion, measured slower than the division it
  would replace.) `multiply` uses Toom-3 from 1500 limbs (48000 bits), about
  a fifth faster at 3000 to 9000 limbs. Results are unchanged (#3933).
