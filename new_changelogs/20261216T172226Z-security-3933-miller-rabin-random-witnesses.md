- **`bignum.is_probable_prime` no longer calls psi_13 prime.** Its witnesses
  were the first 13 primes, whatever `rounds` asked for, and a fixed list
  decides nothing past psi_13 = 3317044064679887385961981, which is
  1287836182261 x 2575672364521 and passes all 13: it came back prime even at
  40 rounds, and a composite can be built to pass any fixed set. From 82 bits
  up each of the `rounds` witnesses is now drawn from the OS CSPRNG, so a
  composite passes with probability at most `4^-rounds` whoever chose it.
  Below psi_13 the fixed bases still decide, exactly with all 13 (#3933).
