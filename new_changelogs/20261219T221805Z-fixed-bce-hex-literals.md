- **The bounds prover reads hex and binary literals.** A mask, constant
  index or loop bound written `0x3f` or `0b111` was refused, so
  `T[x & 0x3f]` kept its check while `T[x & 63]` was proven. Both forms
  are now read as decimal ones are, with negative values and values above
  `INT32_MAX` still refused. Across aether-extra-cryptography this proves
  20 more checks (des3's S-box lookups, Tiger's tables).
