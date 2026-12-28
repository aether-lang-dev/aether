- **`ae test` runs a test that imports a compiled package.** It never looked
  for the library, so the import was unresolved and the test failed to
  compile, though `ae run` ran it. Each test now links the compiled packages
  and host bridges it imports, and no other test's. A library that is refused
  fails its own test, with the reason (#4261).
