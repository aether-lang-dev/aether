- **`fs.statvfs` works on Windows.** It always failed there ("cannot
  statvfs path"). It now asks GetDiskFreeSpaceExW for the volume the path
  is on, so `fs.statvfs("C:/")`, a folder or a file give total, free and
  available bytes; a path that does not exist is still an error.
