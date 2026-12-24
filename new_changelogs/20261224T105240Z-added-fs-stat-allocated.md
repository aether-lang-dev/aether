- **`fs.Stat` has `allocated`, the bytes a file takes on the disk**, beside
  `size`, its length: `st_blocks * 512` on a Unix, `GetCompressedFileSizeW`
  on Windows. A sparse or compressed file's is below its length, so a file
  explorer no longer shows it as big as its length. Struct literals that
  list the old fields still build (a field left out is 0).
