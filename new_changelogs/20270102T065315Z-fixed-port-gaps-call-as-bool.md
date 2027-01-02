- **`call(f) as bool` takes the closure's result as a bool**, where `f` is a
  bare `fn`, as `call(f) as string` and `let b: bool = call(f)` do. It was
  refused as a cast of an int to a bool (E0200).
