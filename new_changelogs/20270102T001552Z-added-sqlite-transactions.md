- **`contrib.sqlite` has transactions that nest, and a busy timeout.**
  `begin`, `commit` and `rollback` each end or start the innermost one: a
  `begin` inside a transaction is a savepoint, so a function that uses them can
  be called from inside another's transaction. `busy_timeout(db, ms)` waits for
  another connection's lock instead of failing at once, and `in_transaction(db)`
  says whether one is open.
