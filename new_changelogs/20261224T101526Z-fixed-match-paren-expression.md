- **`match (a % 8) / 3 { … }` parses.** `match` took parentheses after it as
  its own and then wanted the `{`, so an operator after the `)` was a parse
  error. The parentheses are now part of the expression, as in any other
  place; `match (x) { … }` reads as before.
