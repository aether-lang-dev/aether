- **`fs.file_stat` reports a link as a link on Windows.** It used the CRT's
  `_stati64`, which follows a link, so a link to a file read as a file and
  a link whose target was gone read as missing, where on a Unix it reads
  the link itself (lstat). It now looks at the directory entry first and
  reports a symbolic link or a junction as `STAT_KIND_SYMLINK`, with the
  link's own size and time.
