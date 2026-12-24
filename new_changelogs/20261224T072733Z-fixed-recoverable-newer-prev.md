- **`std.recoverable` says "newer" for a newer copy before.** With `path`
  damaged or gone and `path.prev` from a newer version, `read` and `write`
  said "no good copy" rather than that the copy before is newer, as they do
  for a newer `path`. Nothing was written either way; now the error says so,
  as moi-settings does.
