- **A line that starts with `-` no longer drops a term silently.** Aether
  ends a statement where a line starts with an operator, so `t = a` followed
  by a line `- b` was `t = a` and a negation nothing read, and `t` was `a`
  with no error (`+ b` was refused, there being no unary plus). An
  expression statement that computes a value only to drop it, a name, a
  literal, a field or element read, or operators over them, is error E0702
  now; for a leading `-` the message says to end the line above with the
  operator. Calls, `x++` and the value a block yields (an `or { }`
  handler, a value match's arm) are not affected (#4144).
- **The help for a line-leading `||` no longer suggests parentheses.** It
  said to parenthesise the wrapped condition, but a line that starts with an
  operator ends the expression inside parentheses too, so following it gave
  another error. It names only what works: the operator at the end of the
  previous line (#4145).
