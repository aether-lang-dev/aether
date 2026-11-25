- **`__func__` names the function it is written in, not the C function its
  body became.** It was C's own `__func__`, which names whatever codegen
  emitted the body as: `_aether_clause0_pick` in a function written as
  several clauses, `first__aether_view` in the unchecked view of a function
  indexing a slice, the bound symbol of a `@c_callback`, `aether_main` in
  the main of an `--emit=lib` build, and `helper__aether_inline` in a
  program's `@inline` function, so adding `@inline` changed what a program
  printed. It is now the function's own name, the one a contract's message
  gives it (a module's functions carry the module's prefix, as before). A
  closure's body keeps the name of its generated C function.
