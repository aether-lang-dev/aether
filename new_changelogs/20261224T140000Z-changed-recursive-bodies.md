- **Recursive functions run faster.** A program's own function that calls
  itself now has a private C body, which C optimises as it does any static
  function; the function's external symbol stays and calls it. On
  `benchmarks/core/layout.ae` a tree sum runs 1.96x faster, binary trees
  1.62x and a scene graph update 1.35x. Not at `-O0` or with `--units`
  (#4187).
- **A panic's trace names static functions.** On Linux and FreeBSD the trace
  left out, or misnamed, every frame of an imported function, which has no
  dynamic symbol. The names now come from the program's symbol table (#4187).
