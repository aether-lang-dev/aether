- **`unicode.grapheme_len` and `grapheme_substring` no longer join a consonant
  to a virama that follows something other than a consonant.** Unicode's rule
  GB9c keeps a consonant, a virama and a consonant together only when the run
  before the virama began at a consonant. The vendored utf8proc 2.12 joined
  after any virama, so `"1"` + U+09CD + U+0995 (a digit, the Bengali virama,
  KA) counted as one cluster instead of two. Our wrapper now tracks where the
  run began and restores the break; utf8proc itself is unchanged. Conjuncts
  such as क्ष are still one cluster.
