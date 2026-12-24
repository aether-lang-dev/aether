- **`std.recoverable` takes options: a size limit, and setting damage
  aside.** `read_with` / `write_with` take a `recoverable.Options`
  (`options()` gives the defaults `read` and `write` use): `limit` replaces
  the 1 MiB `LIMIT` for the file, the copy before and the text, and
  `set_aside_damaged` lets a write that finds no good copy move a damaged
  file to `path.damaged` (then `.damaged-2` and on) and save, rather than
  refuse until someone mends it by hand. A file that cannot be read, is past
  the limit or is from a newer version is still an error with nothing
  touched. `read` and `write` and their error texts are unchanged.
