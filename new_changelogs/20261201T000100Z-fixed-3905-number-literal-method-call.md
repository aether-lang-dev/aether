- **`5.helper()` is the method call `helper(5)` everywhere, and a `${...}`
  holds one expression.** A `.` after a number's digits was its decimal
  point before any letter, so `5.helper()` was the float `5.` and then the
  name `helper`: an interpolation dropped the call without a word
  (`"${5.helper()}"` printed 5), and a statement called `helper()` with no
  argument. The dot is now the number's only before a digit, an exponent
  (`1.e5`) or a duration unit (`5.s`); before any other letter it is the
  method call, as `(5).helper()` is. Anything after the expression in a
  `${...}` (`"${a b}"`) was dropped the same way and is now a compile error
  naming it (#3905).
