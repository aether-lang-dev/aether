- **`std.zip` reads archives through a strict `std.bytes.cursor`.** `open`
  walks the end record and the central directory once, with
  `cursor.build`, and hands the archive back only when nothing failed.
  Two refusals are new: an entry count the rest of the archive cannot hold
  (65534 entries in a 300-byte file, or a ZIP64 total of 2^62) is refused
  before the loop it would bound, and a last entry whose extra field or
  comment runs past the end of the archive is refused instead of read
  short. `entry_read` checks the local header and the data's span through
  the cursor. The reader's tests gain every truncation and every
  single-byte corruption of the reference archive, count bombs, and lying
  directory and local-header offsets.
