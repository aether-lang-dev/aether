- **`unicode.lower(s)`: lowercasing beyond ASCII.** Unicode's simple
  lowercase mapping, one code point at a time (`utf8proc_tolower`):
  `lower("CAFÉ")` is `"café"`, `lower("STRAẞE")` is `"straße"`. No context,
  locale or one-to-many mapping, so a word-final `Σ` becomes `σ` and `İ`
  becomes plain `i`; JavaScript's `toLowerCase()` on one character at a time
  gives the same, `İ` aside. The result is not renormalized: compare
  `nfc(lower(s))`. `casefold` remains the operation for caseless matching.
