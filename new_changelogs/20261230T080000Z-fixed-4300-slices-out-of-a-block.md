- **A slice made in an inner block keeps its elements outside it.** In a loop,
  `let row: int[] = [i, 5]` followed by `rows.push(row)`, `last = row`, or the
  same through a struct, an optional, a tuple or a call, left a view of storage
  the next turn wrote over: every row read as the last one, and a row of
  strings was gone. A slice of a fixed array declared in the block (`last =
  x[..]`) did the same. The literal is now a buffer all its names share, and
  the slice of an array is copied when it leaves the array's block, or the
  `match` arm or `or` block that gives it. A slice that stays in its block
  costs what it did. (#4300)
- **Two `or { }` blocks beside each other may declare the same name.** The
  second one's `let q` was left out, and the C did not compile.
