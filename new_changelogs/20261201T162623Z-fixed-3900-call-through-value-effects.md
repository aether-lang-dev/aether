- **A call through a value named like a function no longer reaches that
  function in the effect and purity checks.** `@pure`, `@no_fs`, `@no_net`
  and `@no_os`, `__pure(f)` and `--emit=effects` followed each call in a
  body by its name, so a `@pure` function calling its `fn` parameter
  `shell` was refused as reaching the program's own `shell`, and a program
  that built without the tag failed with it. A call through a value (an `fn`
  parameter or local, a closure local, an `fn` field) is told apart by one
  test that every walk of the call graph makes, and is not followed, as any
  call the analysis cannot classify. `__pure(f)` is now folded after the
  program is type-checked, where that is known (#3900).
