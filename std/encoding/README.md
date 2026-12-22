# std.encoding

Hex, Base64, Base32 and CSV field splitting.

Every encoder takes an explicit **length** alongside the data, because Aether
strings are length-carrying and may contain NUL bytes: passing a length means
a binary payload encodes correctly rather than stopping at the first zero.

Decoders return `string!`, so a malformed input is a value you must handle
rather than a silent empty result. `or { }` is the idiomatic form.

```aether,run
import std.encoding
import std.string

main() {
    data = "Ab"
    println(encoding.hex_encode(string.bytes(data)))

    // Decoders are fallible: handle the failure or propagate it.
    back = encoding.hex_decode("4162") or {
        println("not valid hex")
        return
    }
    println(back)
}
```
```output
4162
Ab
```

## Base64

`base64_encode` emits unpadded output; `base64_encode_padded` adds the `=`
tail. The decoder accepts either.

```aether,run
import std.encoding
import std.string

main() {
    msg = "hello"

    println(encoding.base64_encode(string.bytes(msg)))
    println(encoding.base64_encode_padded(string.bytes(msg)))

    decoded = encoding.base64_decode("aGVsbG8") or {
        println("not valid base64")
        return
    }
    println(decoded)
}
```
```output
aGVsbG8
aGVsbG8=
hello
```

## Base64url

`base64url_encode` is RFC 4648 §5: the same codec over the URL- and
filename-safe alphabet (`-` and `_` in place of `+` and `/`), without padding,
the form JWT and JWS use. `base64url_encode_padded` adds the `=` tail for APIs
that want it. `base64url_decode` accepts padded or unpadded input and rejects
`+`, `/` and anything else outside the alphabet, with the same structural
checks as `base64_decode`. Output is binary-safe (embedded NULs survive).

```aether,run
import std.encoding
import std.string

main() {
    msg = "hello?>"

    println(encoding.base64_encode(string.bytes(msg)))
    println(encoding.base64url_encode(string.bytes(msg)))
    println(encoding.base64url_encode_padded(string.bytes(msg)))

    decoded = encoding.base64url_decode("aGVsbG8_Pg") or {
        println("not valid base64url")
        return
    }
    println(decoded)
}
```
```output
aGVsbG8/Pg
aGVsbG8_Pg
aGVsbG8_Pg==
hello?>
```

## Base32

`base32_encode` emits the standard RFC 4648 alphabet with `=` padding. The
decoder accepts padded or unpadded input in either case, and rejects what no
encoder produces: a final group of 1, 3 or 6 characters, padding that does not
complete the last group to 8, or non-zero bits after the last byte.

## Text encodings

A search over a file's raw bytes finds nothing in a UTF-16 file, where every
ASCII letter comes with a zero byte. `text_detect` names the encoding of a
sample of the bytes (the first few KiB of a file), `text_decode` turns bytes
in a named encoding into UTF-8, and `text_to_utf8` does both. Detection looks
for a byte-order mark, then the zero bytes of UTF-16 and UTF-32 text, then
valid UTF-8, and falls back to Windows-1252; bytes with zeros in no text
pattern are `"binary"`. UTF-16 with no BOM and almost no ASCII (Chinese, say)
has no zeros to go by and is not recognised, and other legacy encodings
(Shift-JIS, KOI8-R) read as Windows-1252. Bad bytes decode to U+FFFD.

```aether,run
import std.encoding
import std.string

main() {
    // "hi" in UTF-16LE: each letter and a zero byte.
    text, name = encoding.text_to_utf8(string.bytes("h\0i\0"))
    println("${name}: ${text}")
}
```
```output
utf-16le: hi
```

## Exports

`hex_encode`, `hex_decode`, `base64_encode`, `base64_encode_padded`,
`base64_decode`, `base64url_encode`, `base64url_encode_padded`,
`base64url_decode`, `base32_encode`, `base32_decode`, `csv_split`, `csv_count`,
`csv_field`, `csv_free`, `text_detect`, `text_decode`, `text_to_utf8`.
