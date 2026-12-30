- **A closure has the function type it is called through.** A closure was
  defined as taking its environment as `_closure_env_N*` and called, through
  a closure value (`call(f, ...)`), as a function taking `void*`. C leaves a
  call through a pointer of another function type undefined, and clang's
  `-fsanitize=function`, part of `-fsanitize=undefined` for C since clang 17
  and so of the fuzz builds, stopped on the first one. A closure now takes
  `void*` and names its environment typed in its first line.
