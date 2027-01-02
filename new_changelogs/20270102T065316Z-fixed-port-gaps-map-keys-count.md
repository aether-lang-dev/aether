- **`string_array_get` on a `map.keys_raw` snapshot no longer reads four bytes
  nothing set.** The snapshot's count was an `int` where a string array's is a
  `size_t`, so an index past the end might not be refused. The two are laid
  out alike now, and the build checks it.
