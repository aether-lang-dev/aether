- **`std.csv` refuses a delimiter that is not a Unicode character.**
  `csv.reader` and the writers took any integer as the delimiter; one below
  0, above U+10FFFF or a surrogate matched nothing when read, and made a
  writer put down bytes that are not UTF-8. It now panics with `csv: expected
  a delimiter that is a Unicode character`. The documentation says that what
  is read back is what was written for fields that are UTF-8.
