- **The API pages show each function's own signature.** docgen took any
  code line starting with a name as a definition, indented or not, so a
  call statement in a body (`free(item)` in `msgpack.array_add`) was
  documented as the definition of `free`, and on six pages a call replaced
  the real signature (`sed.free(pg as ptr)`, `guest.audit(&g, "SPAWN
  refused)`, `spec.fail("${description})`). A definition is now read only
  from the start of its line, and the `fn name(...)` form is read too:
  std.message's exports had no parameters.
