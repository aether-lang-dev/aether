- **A slice parameter bound again no longer leaks what it was given.**
  `v = make([]int, 1)` in a function whose parameter `v` borrowed the
  caller's slice left the new buffer held by nothing: no store gave it back
  and no exit released it (seen with a view of `v` taken first). A
  parameter the function binds again now takes a reference of its own where
  the body starts, as a local does. `free`, `append` and `push` of a
  parameter are refused as before (E0901).
