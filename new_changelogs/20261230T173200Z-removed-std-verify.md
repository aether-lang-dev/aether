- **`std.verify` is gone; its checks are `std.bytes.cursor`'s strict mode.**
  The experimental module (508 lines of C) was a second reader walking the
  same bytes as the cursor. Its reads, `declared`, `within`, `expect_u8`,
  `read_u8_range`, `expect_end`, `reject` and the varints are now cursor
  functions under strict mode (`cursor.strict(c)`, `cursor.failed(c)`,
  `cursor.error(c)`); `mark`, `link` and `link_or_null` moved to
  `std.bytes.cursor.links`, with `links.resolve` in place of `done()`, and
  marks held as a list instead of one bit per input byte. `open(data, len)`
  becomes `cursor.from_slice((data as byte[])[0..len])`, a failed read
  returns -1 as every cursor read does, not 0, and `at_end` is `eof`.
  `examples/03-std/12-verify.ae` is removed with it.
