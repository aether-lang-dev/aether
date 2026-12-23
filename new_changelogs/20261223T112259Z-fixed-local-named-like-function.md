- **A local named like a function keeps its own type.** `for item in ts`
  (or `item = ts[0]`, or `let item: T = ...`) beside a function
  `item(k) -> T?` typed the local `T?`, and `item.id` was refused as a field
  of an optional: the rule that keeps a re-bound optional local optional
  took the function for an earlier binding. A function, actor, module alias
  or type is now never a binding a local re-binds; the local hides it.
  Regression test: `tests/regression/test_local_named_like_function.ae`.
