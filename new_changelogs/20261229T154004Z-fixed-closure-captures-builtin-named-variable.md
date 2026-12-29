- **A closure captures an enclosing variable spelled like a built-in.** A
  parameter or local called `map`, `filter`, `each`, `append` or `clock_ns`
  was undeclared in the closure's C body, and one called `sleep`, `free`,
  `exit` or `atoi` compiled and read the address of libc's function, a wrong
  value with only a C warning. The enclosing scope's variable now hides the
  built-in inside the closure, as it does outside one.
