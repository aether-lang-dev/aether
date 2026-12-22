- **A contract is type-checked.** The predicate of a `requires`, an
  `ensures` or a parameter's `where` was never checked. An undefined name or
  a wrong argument in one failed in the C compiler, and with no types to go
  by the generated check was wrong: `ensures result == "bob"` compared two
  pointers and panicked on `"bob"`. Optionals and bare enum members did not
  compile in one. A clause is now checked as the body is, with the
  parameters, and `result` in an `ensures`, in scope (#4172). An `ensures`
  that named a local of the body is an undefined variable.
- **`ensures` on a function with a `result` of its own.** `return result`
  checked an uninitialised copy, and a defer read the returned value for the
  local. `result` now means the value of a `T!` too, and works for an
  optional and a fixed-size array. A value a broken `ensures` stops is
  released as the panic unwinds; a string was leaked (#4172).
- **A contract may follow a bare type name.** `-> Point ensures ...` and
  `-> f32 requires ...` were parse errors (#4172).
- **A data race between `scheduler_cleanup` and an actor's own thread.** A
  thread ending its actor read `num_cores` while the main thread set it to
  0. The core's lock, which both take, already settled the outcome; the
  thread now relies on it alone.
