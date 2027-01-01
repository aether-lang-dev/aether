# std.zip

A ZIP archive **reader and writer**, over an in-memory byte buffer.

A `.zip` is a container, not a compressed blob: entries (each *stored* or
*deflate*d) indexed by a central directory, located from an end-of-central-
directory record at the tail. `std.zlib` supplies the decompression; this module
parses the container.

**Buffer, not filesystem.** `open(data, len)` reads a `.zip` already in memory
(downloaded over HTTP, unpacked from another archive, embedded in a payload)
with no path or file descriptor, the same posture as `std.json` / `std.cbor` /
`std.resp`. (An extract-to-disk layer belongs on top and is a separate concern.)

```aether,fragment
import std.zip

// `data` is the raw bytes of a .zip (from std.fs.read_binary, a socket, …).
ar, err = zip.open(string.bytes(data))
if string.equals(err, "") != 1 { /* not a zip, or truncated */ }

n = zip.count(ar)
i = 0
while i < n {
    name = zip.entry_name(ar, i)
    if zip.entry_is_dir(ar, i) == 0 {
        body, blen, rerr = zip.entry_read(ar, i)   // decompressed + CRC-checked
        // ... use body (blen bytes) ...
    }
    i = i + 1
}
zip.close(ar)
```

`find(ar, name)` returns an entry index by exact name, or `-1`.

**Reading an archive from elsewhere.** `open` reads the end record and the
central directory through a strict `std.bytes.cursor` in one walk
(`cursor.build`): a field past the end, an entry count the rest of the
archive cannot hold, a directory offset outside it, or a name, extra field
or comment that runs off the end is refused with an error naming it, and
the archive is handed back only when nothing failed. `entry_read` checks the
local header and the data's span the same way before it reads, and checks
the CRC and the size after. A ZIP64 extra field is still read leniently (a
block that runs past the field ends the walk), as before.

## Writing

The mirror of the reader: build an archive in memory, entry by entry, and get
back the raw `.zip` bytes, no path or fd, the same posture as `open`. Writing
an entry to disk is a layer on top and a separate concern.

```aether,fragment
import std.zip

w = zip.writer_new()
zip.writer_add(w, "a.txt", string.bytes(data_a), zip.METHOD_DEFLATE, 6) // level 0..9
zip.writer_add(w, "b.bin", string.bytes(data_b), zip.METHOD_STORED, 0)
zip.writer_add_dir(w, "sub")                                     // a directory entry
out, outlen, err = zip.writer_finish(w)   // `out` is a complete, valid .zip
if string.equals(err, "") != 1 { /* handle */ }
// ... use out (outlen bytes): fs.write_binary, a socket, another archive ...
zip.writer_free(w)
```

`create(name, data, len, method, level)` is the one-shot form for a
single-entry archive. A `METHOD_DEFLATE` entry falls back to `stored` when
compression would not shrink it, and ZIP64 records are emitted automatically
when a size, offset, or entry count exceeds its 32-bit field: the same
records the reader parses back, so a written archive round-trips through
`open`.

`add_dir_tree(w, fs_root, arc_prefix, method, level)` walks a directory on
disk and adds every file under it, naming each entry by its path relative to
`fs_root` with `arc_prefix` prepended.

## Extracting to disk

`extract(data, len, dest_dir, options)` unpacks an archive buffer under
`dest_dir` (`extract_file(zip_path, …)` reads the `.zip` off disk first). Every
entry is decompressed and CRC-checked by the reader before it is written.

```aether,fragment
import std.zip

opts = zip.default_extract_options()   // safe by default
err = zip.extract(string.bytes(data), "out", opts)
if string.equals(err, "") != 1 { /* handle */ }
```

Extraction is **safe by default**, reusing `std.tar`'s guards (sharpened for
ZIP's higher deflate ratios):

- absolute paths, `..` traversal, and backslash/colon tricks that become
  absolute or drive-qualified on Windows are refused;
- an entry is written at its *cleaned* name (`./a//b` is `a/b`), and a parent
  directory of it that already exists in the destination as a symlink (on
  Windows also a junction) is refused, so nothing is written through a link to
  somewhere else;
- `max_entries` / `max_entry_bytes` / `max_total_bytes` cap a zip-bomb. They
  are checked against each entry's declared size, and the reader never returns
  more than that size (see Integrity below);
- `overwrite` (default off) controls replacing an existing file. With it on,
  whatever is at the path (a file, or a symlink) is removed first, so the
  write never follows a link.

`ExtractOptions` is the same struct as `std.tar`'s, field for field, so the
two modules import together and either module's options work with the other's
`extract`. Two of its fields do not apply to zip yet: a zip entry is always
extracted as a file or a directory, never as a symlink, so `allow_symlinks` has
nothing to allow; and modes / mtimes are not restored, so `extract` refuses
`preserve_mode` or `preserve_mtime` set to 1 instead of ignoring them.

## What it covers

- **Methods**: `stored` (0) and `deflate` (8, via `std.zlib`'s raw inflate).
  Any other method is refused with a clear error, not silently mis-decoded.
- **ZIP64**: 64-bit sizes, offsets and entry counts (archives over 4 GiB or
  past 65535 entries) via the ZIP64 EOCD record and locator.
- **Integrity**: every `entry_read` verifies the entry's CRC-32 and its size
  against the central directory, and returns an error on mismatch: a stored
  entry's compressed and uncompressed sizes must be equal, and a deflate
  entry must inflate to exactly its uncompressed size. So `entry_read` never
  returns more bytes than `entry_size` reports. Inflation runs through
  `std.zlib`'s `inflate_raw_max`, capped at the stated size, so a deflate
  entry that lies about its size is stopped as it crosses the claim rather
  than expanding in memory first.
- **Locating the central directory**: the end-of-central-directory record is
  the last one whose comment length reaches exactly the end of the buffer, so
  an archive comment that happens to contain the record's signature cannot
  hide the real one.
- **ZIP64 range checks**: a 64-bit size or offset at or past 2^63 (negative
  once read) refuses the archive in `open`; one beyond the buffer is an error
  from `entry_read`, never narrowed into a wrong in-range offset.
- **Metadata from the central directory**, not the local file headers (a local
  header may zero its sizes and defer them to a trailing data descriptor).

## What it refuses (clearly, not silently)

Encrypted entries (general-purpose bit 0), multi-disk / spanned archives,
compression methods other than stored/deflate, and sizes or offsets that are
out of range each return a descriptive error rather than garbage. A buffer with no EOCD record (not a zip, or truncated) is
rejected by `open`.

## Not in scope (yet)

Preserving Unix modes / mtimes on extraction (a zip's external-attributes
field could carry them), and symlink entries (rare, and an escape vector: the
base reader treats every entry as a file or directory). Filed as follow-ups on
the tracking issue.

## Exports

Reader: `METHOD_STORED`, `METHOD_DEFLATE`; `open`, `close`; `count`, `find`;
`entry_name`, `entry_size`, `entry_compressed_size`, `entry_method`,
`entry_crc32`, `entry_is_dir`, `entry_is_encrypted`; `entry_read`.

Writer: `writer_new`, `writer_add`, `writer_add_dir`, `writer_finish`,
`writer_free`; `create`; `add_dir_tree`.

Extract: `ExtractOptions`, `default_extract_options`, `extract`,
`extract_file`.
