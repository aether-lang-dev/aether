# Proposal: a checked reader for untrusted byte images (answered)

For Nic. From Paul, 2026-12-18, against Aether 0.994.0: `std.verify`, a
reader for bytes the program does not trust (bounds-checked reads, counts
checked against what remains, shortest-encoding varints, offsets checked
against marked element starts, one verdict), written in C as an
experiment, with six questions. This note keeps the questions, records
Nic's answers, and says what was done with them. The original text is in
the history of this file.

## The answers, and what was done

1. **A module, or a strict mode of `std.bytes.cursor`?** A strict mode:
   one reader for bytes, with a sticky failure and `declared()` when the
   input is not trusted, and the link checking as a small piece beside it.
   Two readers that both walk bytes would drift.
   *Done.* `cursor.strict(c)` records the first failure with its offset
   (`cursor.error`), makes every later read and check a no-op, and refuses
   a seek outside the input instead of clamping it; `cursor.failed(c)` is
   the verdict. `declared`, `within`, `skip`, `expect_u8`,
   `read_u8_range`, `expect_end` and `reject` sit beside the reads. The
   links are `std.bytes.cursor.links` (`mark`, `link`, `link_or_null`,
   `resolve`). `std.verify` is deleted.
2. **Is the name right?** The question went away with the module.
3. **One walk that builds, the value released only on a true verdict?**
   Yes: the verifying walk and the building walk must not be separate.
   *Done.* `cursor.build(data, walk, drop)` calls `walk` (a closure or a
   function) with a strict cursor; what it returns comes back only when
   nothing failed, and otherwise `drop` (a function) releases it. This holds for the value only: a walk
   that acts on what it read before it returns (writes a file, sends a
   message) does so whatever the verdict.
4. **A lenient varint read?** Yes, as its own read, with the strict one
   the default, so that padded LEB128 (WebAssembly, DWARF, protobuf) can be
   read. *Done.* `read_uleb` / `read_sleb` take only the shortest
   encoding; `read_uleb_lenient` / `read_sleb_lenient` take padded ones.
   Both still refuse more than 10 bytes and more than 64 bits; a format
   with a tighter limit (WebAssembly's 5 bytes for a u32) checks it
   itself.
5. **A cap on the mark bitmap?** No bitmap: one bit per input byte made
   the memory a function of the input's size. Marks are a list, sized by
   the number of marks, as the links already were. *Done:* eight bytes a
   mark and sixteen a link, sorted and searched at `resolve`.
6. **One real reader first?** Zip first, in the same change, and nothing in
   AGENTS.md beyond "experimental" until zip reads through it. *Done.*
   `zip.open` reads the end record, the ZIP64 records and the central
   directory with `cursor.build`, and `entry_read` checks the local header
   and the data's span through the cursor. AGENTS.md says only that the
   strict mode exists and is experimental.

And: "500 lines of hand-written C in a module about memory safety is the
part I like least. If unsigned 64-bit arithmetic is what pushed it into C,
I'd rather fix that in Aether."

*What was found.* Aether's `uint64` already did what the reader needs:
logical shifts, wrapping, masks, unsigned compares and division, bytes
widened into it, conversions to and from `long`. The gap was a comparison
of a signed and an unsigned integer: it went to C as written, and C
converts the signed side to the unsigned type, so a `uint64` 3 was not
greater than a `long` -5, with no diagnostic. That is the mistake a reader
makes when it holds a count read from its input in a `uint64` and compares
it with a signed remainder. Such a comparison now compares values, each
operand evaluated once; a constant on either side keeps C's meaning, so a
wide hex literal still names a bit pattern
(`tests/regression/test_mixed_sign_compare.ae`). `u > -1` for an unsigned
`u` is still false, as in C; a warning for it would be a separate change.

*What was done.* The cursor is written in Aether, the old lenient reads
included: the cursor's 275 lines of C (`aether_bytes_cursor.c` and `.h`)
and `std.verify`'s 673 are gone, and no C remains for either. Every element
read goes through a bounds-checked slice index as well as the cursor's own
checks, so a mistake in the cursor panics rather than reading outside the
input; breaking the cursor's length check made the suite stop on that
panic.

*Found on the way.* Fuzzing `std.zip` under clang's `-fsanitize=function`
stopped on the first call through `cursor.build`'s walk: a closure was
declared as taking its environment typed and called through a pointer
taking `void*`, an undefined call in C. The compiler now declares it
`void*`. A second case remains: a closure with no result, called as a
statement through an untyped `fn`, is called through a type that returns
`int`. That is why `build`'s `drop` is a plain function (`fn(ptr)`), called
through its own type, and not a closure; fixing the untyped call is a
separate change.

## Limits, stated plainly

- It checks structure, not integrity: edited payload bytes are still well
  formed. A checksum or a signature shows the file is the one written.
- First failure only: one message and one offset per walk.
- A failed read returns -1 (null or an empty view for the spans), which can
  also be a legal value, so with untrusted input the caller asks
  `failed(c)` and does not judge a read by its value.
- A cursor reads the memory of its buffer or slice as it was when it was
  made: the buffer must not grow, shrink or be freed while the cursor
  reads it. (`cursor.new(b)` used to look the buffer up on each read; a
  cursor that kept the bytes handle would have needed every caller to
  declare the buffer `@keep`.)
- The input is at most 2 GB (`int` offsets), as before.
- `std.zip` reads a ZIP64 extra field leniently, as it did before: a block
  that runs past the field ends the walk, and a value the field has no room
  for leaves the 32-bit sentinel in place.

## Running it

```sh
./build/ae test std/bytes/cursor/test_cursor.ae
./build/ae run std/zip/test_zip.ae
./build/ae run tests/regression/test_mixed_sign_compare.ae
```
