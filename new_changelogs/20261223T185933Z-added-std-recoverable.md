- **`std.recoverable`: a small text file kept with the copy before it.**
  `recoverable.write(path, text, check)` moves the file it replaces to
  `path.prev` and puts the new text at `path`, each by a rename, so a crash
  leaves the old file or the new one (on Linux, macOS and the BSDs; best
  effort on Windows). `recoverable.read(path, check)` gives the text and
  where it came from: `CURRENT`, `PREVIOUS` when `path` is damaged or gone
  and the copy before it is good, or `MISSING` on a first run. `check` is
  the caller's parser, a closure that returns `GOOD`, `DAMAGED` or `NEWER`.
  A file that cannot be read is an error and never a first run; a pair with
  no good copy, and a file from a newer version, are neither read past nor
  written over. For preferences and saves, at most 1 MiB. A port of moi's
  `read-snapshot` and `write-snapshot!` (MIT).
