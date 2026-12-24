- **`fs.write_atomic` syncs on Windows too.** The temporary file was only
  flushed to the C library there, not to the disk, before the rename, so a
  power cut could leave the destination neither old nor new. It is now
  `_commit`ted (Windows' fsync) first, and the rename (MoveFileExW) is asked
  to return only once it is on the disk. `fs.rename` is unchanged.
