- **A quote takes a cast between numbers.** `n as float` in a quote or a
  `@quotable` function was refused ("can't be quoted"); it is now a `CAST`
  node, and `quote.VERSION` is 3. Quotes without one keep their hashes. A
  back end needs to know the new node.
