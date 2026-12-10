- **`@frees` now means the call takes the pointer, so a container's insert can
  say so (#4029).** A function whose parameter is `@frees` may store it into a
  field, an element or through a pointer, or pass it to another `@frees` or a
  keeping parameter (`@keep`, an extern's `@retain`), as well as free it or
  find it null; the caller's name is dead after the call either way.
  `msgpack.array_add` / `map_set`, `cbor.set` and the other cbor setters,
  `cbor.tag`, `resp.array_add` / `map_add` / `free_value` and
  `rsa.key_from_components` declare it, and free what they refuse, so a read
  or a free of a value already handed to one is now E0903 at compile time
  instead of a double free at run time. The E0903 help names the call that
  took the value.
