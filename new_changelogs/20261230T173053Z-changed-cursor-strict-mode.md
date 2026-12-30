- **`std.bytes.cursor` is written in Aether and has a strict mode for
  untrusted input.** The cursor's 182 lines of C are gone; every element
  read now goes through a bounds-checked slice index as well as the
  cursor's own checks. `cursor.strict(c)` records the first failed read or
  check with its offset (`cursor.error`), makes every later operation do
  nothing, and refuses a seek outside the input instead of clamping it;
  `cursor.failed(c)` is the verdict. New beside the reads: `declared` (a
  count read from the input must fit in what remains, tested without
  computing the product), `within`, `skip`, `expect_u8`, `read_u8_range`,
  `expect_end`, `reject`, the varints `read_uleb` / `read_sleb` (shortest
  encoding only) and `read_uleb_lenient` / `read_sleb_lenient` (padded
  encodings too, as WebAssembly, DWARF and protobuf allow), and
  `cursor.build(data, walk, drop)`, which reads in one walk that also builds
  and hands the value back only when nothing failed. `std.bytes.cursor.links`
  checks that offsets inside the input name element starts, with memory in
  proportion to the number of marks and links. Lenient reads behave as
  before, with one change: `cursor.new(b)` now reads the buffer's memory as
  it was when the cursor was made, so the buffer must not grow, shrink or be
  freed while the cursor reads it. Experimental.
