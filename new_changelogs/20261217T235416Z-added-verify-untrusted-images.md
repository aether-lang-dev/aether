- **`std.verify`: a checked reader for untrusted byte images.** A new,
  experimental stdlib module for bytes from outside the program (a file
  another party wrote, a peer's wire message). Reads are bounds-checked
  (`read_u8` to `read_le_u64`, shortest-encoding `read_uleb`/`read_sleb`),
  `declared(n, unit)` checks a wire count against what remains without
  computing the product, `expect_u8`/`read_u8_range` check tags, and
  `mark` with `link`/`link_or_null` checks that offsets into the image
  name element starts. The first failure is recorded with its offset and
  stops the walk; `done()` says whether the whole walk passed. Walking
  the image before building from it is a convention the caller keeps,
  not something the module enforces. It checks structure, not integrity.
  No existing std reader uses it yet, padded LEB128 is refused, and the
  API may change; the limits are listed in `std/verify/README.md` and
  `docs/asks/PROPOSAL-verify-untrusted-images.md`. 39 co-located tests
  and a worked example, `examples/03-std/12-verify.ae`.
