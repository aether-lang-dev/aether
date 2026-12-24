- **A bounds check goes away when the two sides of the bound are in different
  tests.** Two `requires` clauses, two rejecting `if`s in a row, an `if`
  inside an `if`, or a clause and an `if` now prove an index as one test with
  `&&` did (#4190).
