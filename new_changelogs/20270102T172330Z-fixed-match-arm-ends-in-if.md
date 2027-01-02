- **An `if` that ends a `match` arm's block gives the arm's value.**
  `"a" -> { m = n + 1  if m > 3 { 7 } else { m } }` gave 0, with a warning.
  It gives a value when each branch ends in one or leaves, and a branch may
  hold statements first.
