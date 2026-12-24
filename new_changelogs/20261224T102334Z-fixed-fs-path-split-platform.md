- **`fs.path_dirname`, `path_basename` and `path_extension` follow the
  platform.** A backslash separated on every platform, so on a Unix, where
  it is an ordinary letter, `a\b.txt` came out as `b.txt`; it is now a
  separator on Windows only. And on Windows `path_dirname("C:/a")` gave
  `C:`, which Windows reads as the current folder on drive C; it now gives
  the drive's root, `C:/`.
