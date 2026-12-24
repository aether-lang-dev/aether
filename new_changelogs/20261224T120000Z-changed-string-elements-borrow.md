- **Loops over a slice of strings are about 2.7 times faster when they only
  read.** `for w in words` borrows the string instead of taking and giving
  back a reference on every step, and so does an element passed straight to
  a `std.string` function that only reads it, `string.length(words[i])`.
  Adding up a million lengths takes 6 ns per element, from 16 to 18 (#4188).
