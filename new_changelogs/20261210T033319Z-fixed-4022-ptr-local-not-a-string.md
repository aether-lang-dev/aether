- **A local first bound to a pointer is no longer turned into a string by a
  later string binding (#4022).** `h, err = audio.stream_open(...)` then
  `h, n = make_pcm(...)` (or `p = getenv("X")` then `p = "x"`) made the whole
  local a string, and its first value went in as a string place takes a
  pointer that is no counted string: as a copy of the bytes it pointed at.
  A later `audio.unload(h)` got the copy. Such a re-bind, plain or in a tuple
  slot, is now refused, naming the local; use a new name for the string. A
  local first bound to `null` still becomes a string (`s = null` then
  `s = "x"`).
