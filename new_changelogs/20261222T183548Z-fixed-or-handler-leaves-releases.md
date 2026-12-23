- **An `or` block handler that leaves no longer leaks the error.** In
  `v = f() or { return "ERR" }` (or `or { return err }`, `or { break }`,
  `or { continue }`) the failed call's error message, and for a string
  result its value, were released only after the handler's statements, so
  a handler that left skipped the release: every failure leaked the message,
  which an interpolated one (`"unknown '${name}'"`) makes a fresh string.
  The handler now has a scope of its own whose every exit releases them;
  `or { return err }` still hands over a live message. Regression test:
  `tests/regression/test_or_handler_leaves_releases.ae`.
