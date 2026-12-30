- **Deep recursion inside a `try` no longer slows with the square of its
  depth.** Each new owned value searched the whole list of what a panic
  would release. 16,000 levels of a string-building recursion took 388 ms
  inside a `try` and 2 ms outside; they now take 3 ms. Past 64 entries the
  list is looked up through an index.
- **A `try` nested more than 32 deep is a panic, not an abort.** The process
  stopped with "try/catch nesting exceeded 32", which no outer `try` saw. The
  innermost of the 32 now catches it.
- **A deadline ends a function that calls itself for ever.** The C compiler
  makes a loop of `return f(x)`, `return 1 + f(x)` or a last statement
  `f(x)`, and with no loop in the source it had no safe point: a library
  call's deadline or cancel never ended it, and `aetherc --preempt` never
  yielded in it. Such a function now has a loop head's check at its entry.
- **A native fault in a `try` inside an actor's step no longer leaves dead
  entries behind** (`AETHER_CATCH_SIGNALS=1`). What the `try` had held stayed
  listed for the step, and a later panic there wrote to stack slots of
  functions that had gone.
