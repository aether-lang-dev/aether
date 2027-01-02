- **Two new warnings.** W1014: a push into a slice of a struct parameter, the
  function's own copy, that nothing reads afterwards (`add(l: Lane) {
  l.xs.push(1) }`), so it does nothing. W1015: a closure given to a `ptr`
  parameter of a function that never opens it with `unbox_closure`, which
  compiled without a word and read the closure's box as some other pointer.
