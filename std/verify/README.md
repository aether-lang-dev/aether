# std.verify

A checked reader for byte images the program does not trust: a file
another party wrote, a peer's wire message, a cached serialization.

Every read is bounds-checked, a count read from the image is checked
against what remains before it is used, and offsets that point back into
the image are checked against the element starts the walk found. The
first failure is recorded with its offset, later operations do nothing,
and `done()` says whether the whole walk passed.

The intended use is to walk the whole image first and build a value only
when `done()` is true. That order is a convention the caller keeps; the
module does not enforce it (see [Limits](#limits)).

It checks **structure**, not **integrity**: an image whose payload bytes
were edited is still well formed and passes with the wrong numbers in
it. Use a checksum to know the file is the one that was written.

## The contract

1. `open(data, len)` / `open_bytes(b)` return a verifier that **borrows**
   the image. Keep the image alive, unmodified, until the verifier is
   freed.
2. Walk the image with the reads and checks. Every operation records
   the **first** failure — with the offset that broke it — and from then
   on every operation is a no-op: the verifier freezes where the image
   broke it.
3. `done()` resolves the pending links against the marked element
   starts and is true when nothing failed. Build values only after it
   is true.
4. A failed read returns 0, which is also a legal value: ask `failed()`
   or `done()`, do not judge by the value.
5. A false verdict is final for that verifier. For a corrected image,
   open a fresh one.

## A whole image, walked

A minimal "TYNA" record image: a 4-byte magic, a uleb count, then count
6-byte records — `tag:u8`, `payload:u8`, `link:u32le` (an offset into
the image itself, 0 = null). The walk marks each record's start, queues
each link, and demands an exact end; one byte tampered with and the
second walk refuses.

```aether,run
import std.verify
import std.bytes

extern exit(code: int)

// Walk a TYNA image under the verify discipline: phase 1 only — the
// verdict comes back with the first failure's reason ("" when verified).
fn walk(b: ptr) -> (bool, string) {
    v, err = verify.open_bytes(b)
    if err != "" {
        return false, err
    }
    magic = verify.read_be_u32(v)
    if magic != 0x54594E41 {
        verify.reject(v, "not a TYNA image")
    }
    count = verify.read_uleb(v)
    // The count gates everything after it: 6 bytes per record must fit
    // what remains, checked overflow-safe, before the loop may use it
    // as a bound.
    verify.declared(v, count, 6)
    if !verify.failed(v) {
        i = 0
        while i < count && !verify.failed(v) {
            start = verify.pos(v)
            _tag = verify.read_u8_range(v, 1, 2)
            verify.skip(v, 1) // the payload byte
            link = verify.read_le_u32(v)
            verify.mark(v, start)
            verify.link_or_null(v, link)
            i = i + 1
        }
        verify.expect_end(v)
    }
    ok = verify.done(v)
    reason = verify.error(v)
    verify.free(v)
    return ok, reason
}

main() {
    b = bytes.new(11)
    bytes.set(b, 0, 0x54) // 'T'
    bytes.set(b, 1, 0x59) // 'Y'
    bytes.set(b, 2, 0x4E) // 'N'
    bytes.set(b, 3, 0x41) // 'A'
    bytes.set(b, 4, 1)    // 1 record (uleb)
    bytes.set(b, 5, 1)    // tag 1
    bytes.set(b, 6, 88)   // payload 'X'
    bytes.set(b, 7, 0)    // link = 0: null
    bytes.set(b, 8, 0)
    bytes.set(b, 9, 0)
    bytes.set(b, 10, 0)
    bytes.set_length(b, 11)

    ok, reason = walk(b)
    if !ok {
        println("BUG: the well-formed image refused: ${reason}")
        exit(1)
    }
    println("the image verifies: 1 record")

    bytes.set(b, 7, 9) // tamper: the link now names offset 9, no record
    ok2, reason2 = walk(b)
    println("refused = ${!ok2}: ${reason2}")
    bytes.free(b)
}
```

```output
the image verifies: 1 record
refused = true: link at offset 11: 9 is not a marked element start
```

## What is checked

| Threat | Primitive |
|---|---|
| Truncation and extension | `expect_end` — the walk must end exactly at the image's end |
| A declared length the image cannot hold (count bombs, overflow) | `declared(n, unit)` — `n * unit` fits what remains, checked without ever computing the product |
| Tags and magic outside their range | `expect_u8`, `read_u8_range` |
| Non-canonical varints | `read_uleb` / `read_sleb` — shortest encoding only, at most 10 bytes, at most 64 bits |
| Links that are not element starts | `mark` + `link` / `link_or_null`, resolved at `done()`; a link may point forward |
| Reads past the end, offsets out of the image | every read is bounds-checked; `seek` / `skip` / `within` / `read_view` are overflow-safe |
| Format rules no primitive names | `reject(msg)` — a semantic refusal, recorded at the offset |

What is **not** checked: integrity (use a checksum), and meaning beyond
the primitives. That a payload is valid UTF-8, or that a tag means what
the format says, is the reader's check, recorded through `reject`.

## Limits

- **The order is by convention.** A read returns its value at once;
  nothing stops a caller building from it before `done()`.
- **Two walks must agree.** The shape below verifies, then walks the
  image again to build. The format's layout is written twice, and the
  two must read the same bytes the same way.
- **Shortest-encoding varints only.** WebAssembly, DWARF and protobuf
  accept padded LEB128; `read_uleb` and `read_sleb` refuse it.
- **Images are at most 2 GB** (`open` takes an `int` length), and the
  link-target bitmap is one bit per image byte with no cap.
- **Queued links cost 24 bytes each** until the verifier is freed, and
  `link` reads nothing from the image, so the caller's loop bounds the
  table.
- **No std reader uses this module yet.** It is new and may change.

## The shape of a reader

Phase 1 walks and checks; phase 2 builds, and only on a true verdict:

```aether,fragment
v, err = verify.open_bytes(image)
if err != "" {
    return null, err
}
defer verify.free(v)

// Phase 1 — verify. Nothing is built yet.
count = verify.read_uleb(v)
verify.declared(v, count, record_size)
if verify.failed(v) {
    return null, verify.error(v) // bail before the count bounds a loop
}
i = 0
while i < count && !verify.failed(v) {
    start = verify.pos(v)
    // ... read the record's fields, all bounds-checked ...
    verify.mark(v, start)
    verify.link_or_null(v, child_offset)
    i = i + 1
}
verify.expect_end(v)
if !verify.done(v) {
    return null, verify.error(v)
}

// Phase 2 — the walk passed; build the value from the image.
// (Walk it again, or hand its bytes to the structure the format names.)
```

Check `failed()` straight after `declared`: a wire count is a number
from the other side, and it should not bound a loop or size an
allocation until it has passed.

## API

| Call | Returns |
|---|---|
| `open(data, len)` / `open_bytes(b)` | `(verifier, "")` or `(null, error)` |
| `free(v)` | — frees the verifier; not the borrowed image |
| `done(v)` | `bool` — the verdict: links resolved, image verified |
| `failed(v)` | `bool` — any failure recorded so far (the early bail) |
| `error(v)` | `string` — the first failure, naming its offset; `""` when clean |
| `pos(v)` / `remaining(v)` | `long` — the walk's offset / bytes left |
| `at_end(v)` | `bool` — pure query |
| `seek(v, pos)` / `skip(v, n)` | `bool` — bounds-checked move / advance |
| `read_u8(v)`, `read_be_u16/u32/u64(v)`, `read_le_u16/u32/u64(v)` | `int` / `long` — the value, or 0 recorded |
| `read_uleb(v)` / `read_sleb(v)` | `long` — canonical varint, as a bit pattern |
| `read_view(v, n)` | `ptr` — borrowed view of the next `n` bytes, or null recorded |
| `expect_u8(v, want)` / `read_u8_range(v, lo, hi)` | `bool` / `int` — tag match / in-range byte |
| `reject(v, msg)` | `bool` — a semantic refusal recorded |
| `declared(v, n, unit)` | `long` — `n` when it fits, 0 recorded |
| `within(v, off, n)` | `bool` — the range lies in the image |
| `expect_end(v)` | `bool` — the walk ended exactly at the end |
| `mark(v, off)` | `bool` — `off` registered as a link target |
| `link(v, off)` / `link_or_null(v, off)` | `bool` — pending link queued (0 strict / null) |

## Notes

- **Bit patterns.** `read_be_u32` returns its value's bit pattern in an
  `int` (the top bit becomes the sign bit); the u64 and varint reads
  return `long` bit patterns — `2^63` and up come back negative. For
  the unsigned interpretation use `std.bits` (`lsr32`, `lsr64`, …).
- **Zigzag fields** (protobuf `sint`, self-relative offset pools) are
  uleb plus a zigzag transform: decode with
  `bits.lsr64(u, 1) ^ (0 - (u & 1))` on the `read_uleb` result.
- **Marks.** The link-target bitmap is allocated on the first `mark`,
  so an image with no links does not allocate it.
- **`std.bytes.cursor`** is the reader for trusted buffers: it returns
  -1 at EOF and leaves the rest to the caller. `std.verify` records the
  failure and stops the walk.
- **`std.schema`** validates untyped key→value maps (an HTTP body, a
  config) and is unrelated.
- **Capabilities.** The module imports only `std.bytes` and computes:
  it is usable under `--emit=lib` with no capabilities granted.
- The worked end-to-end example, with a count bomb and a truncation, is
  [examples/03-std/12-verify.ae](../../examples/03-std/12-verify.ae).