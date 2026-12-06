- **String literals take Unicode escapes.** `\uXXXX` (exactly four hex
  digits) and `\u{X}` to `\u{XXXXXX}` (one to six) are the code point's
  UTF-8 bytes, in a plain literal and in the text of an interpolated one
  alike: `"\u25a6"` is the three bytes of ▦. Before, `\u` was the letter
  `u`, so that literal was the five characters `u25a6`, without a word. A
  `\u` of another shape, a surrogate (U+D800 to U+DFFF) or a value past
  U+10FFFF is a compile error at the escape. A lexer error in a string
  nested in a `${...}` (that escape, or a misplaced `_` in a number) is now
  reported as itself rather than as "unexpected '...' in an interpolation".
