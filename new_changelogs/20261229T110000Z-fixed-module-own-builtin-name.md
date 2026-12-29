- **A module's own function named as a builtin is the one its calls reach.** A
  module may define `release`, `sleep` or `ref_free`, and an importer's build
  called it, but the same file checked, run or built as a library on its own
  called the builtin: `ae check` refused `release(&h)` (since 0.1041.0), and in
  a library the module's `ref_free(h)` was C's `free()`, with no error. So
  std.csv did not build as a library. An `@extern("sym")` bound under a
  builtin's name now calls the C function it binds too. (#4274)
