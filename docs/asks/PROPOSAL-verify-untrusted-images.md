# Proposal: std.verify, a checked reader for untrusted byte images

For Nic. From Paul, 2026-12-18, against Aether 0.994.0. Qwen4 wrote the
module and the first draft of this note as an overnight experiment;
Claude reviewed both, fixed one bug and rewrote the note. The module is
in the tree so that it can be judged as code. Nothing depends on it yet,
and any part of it can change or go.

## Summary

`std.verify` is a byte reader for input the program does not trust. Every
read is bounds-checked, a count read from the input is checked against
what remains before it is used, and offsets that point back into the
input are checked against the element starts the reader found. The first
failure is recorded with its offset, later operations do nothing, and
one call, `done()`, says whether the whole walk passed.

It is a library discipline, not a guarantee. Nothing stops a caller from
using a value before `done()` is true; the module makes the right order
easy to write and easy to review.

## 1. Why

Several std modules read other parties' bytes, and each checks in its own
way:

- `std.zip` checks a local-file-header offset where it is used, and
  searches for the end-of-central-directory signature by hand.
- `std.truetype` has its own `offset32` for table offsets read from the
  font.
- `std.msgpack` reads through `std.bytes.cursor`, which returns -1 at the
  end and leaves the rest to the caller.
- `std.cbor` has an options struct (depth, element and pair caps) and a
  hardening suite of its own.

These are correct as far as we know. The point is only that each format
re-derives the same few checks.

The idea comes from Goose (github.com/aardappel/goose), whose
`from_bytes` checks the framing, every tag, every length, varint
encoding and every internal link before the bytes become a value. Goose
generates that verifier from its packed layouts, so there the guarantee
is the compiler's. This module takes the checklist and leaves the
guarantee behind.

## 2. The contract

1. `open(data, len)` or `open_bytes(b)` returns a verifier that borrows
   the image. The image must outlive it and must not change.
2. Each read or check that fails records the failure and the offset. Only
   the first is kept. After it, every operation is a no-op and `pos()`
   stays where the failure happened.
3. `done()` resolves the queued links against the marked element starts
   and returns true when nothing failed.
4. A failed read returns 0, which is also a legal value, so a caller
   must ask `failed()` or `done()` and not judge by the value.
5. A false `done()` is final for that verifier.

## 3. The checks

| Problem in the input | Call |
|---|---|
| Truncated, or bytes after the end | `expect_end` |
| A count or length the image cannot hold | `declared(n, unit)`: `n * unit` must fit what remains, tested by division so the product is not computed |
| A tag or magic byte out of range | `expect_u8`, `read_u8_range` |
| A varint that is not the shortest encoding | `read_uleb`, `read_sleb` |
| An offset that is not the start of an element | `mark`, then `link` or `link_or_null`, resolved by `done()` |
| A read, seek or range past the end | every read; `seek`, `skip`, `within`, `read_view` |
| Anything else the format forbids | `reject(msg)` |

## 4. The API

Thirty exports. `open` and `open_bytes` return `(verifier, error)`;
everything after records into the verifier.

```
open(data: ptr, len: int) -> (ptr, string)      open_bytes(b: ptr) -> (ptr, string)
free(v)                                          failed(v) -> bool      done(v) -> bool
error(v) -> string                               pos(v) -> long         remaining(v) -> long
at_end(v) -> bool                                seek(v, pos) -> bool   skip(v, n) -> bool
read_u8 / read_be_u16 / read_be_u32 / read_le_u16 / read_le_u32  -> int
read_be_u64 / read_le_u64 / read_uleb / read_sleb                 -> long
read_view(v, n) -> ptr                           declared(v, n, unit) -> long
expect_u8(v, want) -> bool                       read_u8_range(v, lo, hi) -> int
reject(v, msg) -> bool                           within(v, off, n) -> bool
expect_end(v) -> bool                            mark(v, off) -> bool
link(v, off) -> bool                             link_or_null(v, off) -> bool
```

The intended shape of a reader: open; read the header; pass each count
through `declared` and stop if `failed()`; walk the elements, marking
each start and queueing each link; `expect_end`; `done()`; then build.
`examples/03-std/12-verify.ae` does this for a small made-up format and
shows a bad link, an oversized count and a truncated image being
refused.

## 5. Choices made, and their costs

- **C, not Aether.** The varint and length code wants unsigned 64-bit
  arithmetic throughout, and `std.bytes.cursor`, its nearest relative,
  is C as well. The cost is 500 lines of hand-written C in a module
  whose subject is memory safety. If unsigned arithmetic in Aether is
  awkward enough to push a module into C, that may be worth looking at
  for its own sake.
- **First failure only.** One message and one offset, and the walk
  cannot continue on bad input. A reader that wants every problem in a
  file cannot get it from this.
- **Links resolve at `done()`**, so a link may point forward. The cost is
  a table of queued links, 24 bytes each. `link` reads nothing from the
  image, so the table's size is bounded by the caller's loop and not by
  the module.
- **The mark bitmap** is one bit per image byte, allocated at the first
  `mark`. For a 2 GB image that is 256 MB. There is no cap.
- **`declared` does not advance.** It checks; the reads still do the
  reading.
- **Unsigned values come back as signed bit patterns.** A u32 with the
  top bit set is a negative `int`. Callers convert with `std.bits`.
- **`open` takes an `int` length**, so an image is at most 2 GB.

## 6. Known weaknesses

- **The order is by convention.** A read returns its value at once.
  Nothing prevents building from it before `done()`.
- **Two walks.** The documented shape verifies, then walks the image
  again to build. The format's layout is then written twice, and a
  verifying walk and a building walk that disagree about the same bytes
  would be a hole. A shape where one walk does both, and the value is
  released only on a true verdict, would remove this. It is not built.
- **Shortest-encoding varints only.** WebAssembly, DWARF and protobuf
  accept padded LEB128, so their files cannot be read with `read_uleb`
  as it stands. A lenient variant is needed before the module can read
  those formats.
- **No real format uses it.** The tests and the example use formats
  made up for them. Whether these are the right primitives will show
  only when zip or truetype is moved onto it.
- **A zero-length `read_view` of an empty image** records a failure.
  That is probably wrong.
- **It checks structure, not content or integrity.** Edited payload
  bytes still pass. That a string is valid UTF-8 is the reader's check,
  through `reject`.

## 7. Relation to what exists

`std.bytes.cursor` stays the reader for buffers the program trusts.
`std.schema` validates untyped maps and is unrelated. cbor's options
struct covers limits (depth, counts) that this module does not have.

A fair alternative to a new module is a strict mode of
`std.bytes.cursor` (a sticky failure, plus `declared`), with the link
checking as a small separate piece. That is question 1 below.

Possible later users, all our own code: `std.zip` (its header offsets),
`std.truetype` (the table directory), `std.tar` (entry lengths),
`std.msgpack` and `std.cbor` (declared lengths and tags). Vendored code
(the SQLite amalgamation, libfyaml, PCRE2, utf8proc) is not a candidate
and should not be changed for this.

## 8. What is in the tree

- `std/verify/`: `module.ae`, `aether_verify.c` and `.h`, `README.md`,
  and `test_verify.ae` with 39 tests.
- `examples/03-std/12-verify.ae`.
- Wiring: the Makefile, `runtime/coop_runtime_sources.txt`, the stdlib
  reference row, regenerated `docs/api/`, a changelog fragment, and a
  short AGENTS.md entry.

What was checked:

- The suite passes on macOS (clang) and Ubuntu 22.04 (gcc 11).
- The C compiles with `-Wall -Wextra -Werror -Wconversion` under gcc.
- Breaking each of five guards in turn (the count gate, link
  resolution, the read bounds check, the uleb shortest-encoding test,
  the sleb tenth byte) makes the suite fail.
- `ae fmt`, `check-docs`, `check-tests`, `check-changelog` and
  `check-examples` pass.
- A capability-empty `--emit=lib` build that imports the module, and an
  UBSan and ASan run of a hostile-input harness, were run on the first
  draft and not repeated after the review's fix.

What the review found: `read_sleb` refused the standard ten-byte
encoding of the smallest `long` and of every value below -2^62, and
accepted a tenth byte no encoder writes. The original 37 tests did not
reach a ten-byte signed varint. It is fixed and tested, and it is a
reason to read the C with care.

## 9. Questions for Nic

1. Is this a module, or a strict mode of `std.bytes.cursor`?
2. Is the name right? `verify` also means signature checking in
   `std.cryptography`.
3. Should the two-walk shape be replaced with one walk that builds, the
   value released only on a true verdict?
4. Should there be a lenient varint read?
5. Should the mark bitmap have a cap?
6. Should one real reader (zip is the obvious one) move onto it before
   anything else is said about it in AGENTS.md?

## 10. Running it

```sh
./build/ae test std/verify/test_verify.ae
./build/ae run examples/03-std/12-verify.ae
```
