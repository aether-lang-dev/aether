- **A named function passed to an extern's function pointer parameter is
  cast to the C parameter's type.** A comparator over `*Node` passed the
  checker where `extern qsort(..., cmp: fn(ptr, ptr) -> int)` takes one,
  and the call was emitted as written, so the C compiler refused it
  (`expected 'int (*)(const void *, const void *)'`). The argument now
  meets the one rule a function meets in an Aether function slot (#3953),
  its signature, and goes as its address: cast to the parameter's type, or
  through `void*` where a C header declares the extern (libc, `@c_import`),
  whose own type no Aether type spells. A function of another signature is
  refused naming both, where the C compiler refused it or, for a prototype
  Aether writes, took it as `void*`; `f as fn(...)` still passes it as
  written (#3951).
