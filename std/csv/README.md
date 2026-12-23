# std.csv

CSV read a record at a time, strictly, and written: quoted fields, any line
ending, UTF-8 checked, and errors that say which record and field.

`std.encoding`'s `csv_split` splits one line at a delimiter and knows no
quotes. This module is for files that people and spreadsheets made, where a
field may hold the delimiter, a quote or a line break.

```aether,run
import std.csv
import std.string
import std.strbuilder

main() {
    text = "name,note\r\n\"Lovelace, Ada\",\"said \"\"hello\"\"\"\r\nGrace,\r\n"
    r = csv.reader(string.bytes(text), 44)      // 44 is a comma
    record, err = csv.read(&r)
    while err == "" && record != none {
        cells = record!
        println("${cells.len} fields: [${cells[0]}] [${cells[1]}]")
        record, err = csv.read(&r)
    }

    // A quote out of place stops the reader, and says where.
    bad = csv.reader(string.bytes("a,b\nc,d\"e\n"), 44)
    _first, _e1 = csv.read(&bad)
    _second, e2 = csv.read(&bad)
    println(e2)

    // Written back: quotes only where a field needs them.
    out = strbuilder.new(0)
    csv.write_row(out, ["Lovelace, Ada", "said \"hello\"", "plain"])
    // For a spreadsheet: every field quoted, a formula made text.
    csv.write_safe_row(out, ["=SUM(A1:A9)", "plain"])
    print(string.replace_all(strbuilder.finish(out), "\r\n", "<CRLF>\n"))
}
```
```output
2 fields: [name] [note]
2 fields: [Lovelace, Ada] [said "hello"]
2 fields: [Grace] []
csv: row 2, column 2: unexpected quote in unquoted field
"Lovelace, Ada","said ""hello""",plain<CRLF>
"'=SUM(A1:A9)","plain"<CRLF>
```

## Reading

`csv.reader(data, sep)` takes the bytes and the delimiter's code point (44
for a comma, 59 for a semicolon, 9 for a tab). The delimiter is any Unicode
character but a quote, CR, LF, NUL and the byte order mark; another
panics, as it is a mistake in the program and not in the data. `csv.read(&r)` gives the next
record as a `string[]?` and an error string: `none` and `""` at the end.

- Records end in CR, LF or CRLF. Inside quotes any of them is part of the
  field, as are the delimiter and a quote written twice.
- A blank line is a record of one empty field. A delimiter at the end of a
  line has an empty field after it.
- The input is UTF-8, with a byte order mark allowed before it.

The reader is strict. Each of these stops it, and after an error it gives no
more records:

| Reason | When |
|---|---|
| `invalid UTF-8` | overlong forms, surrogates, a sequence cut short, past U+10FFFF |
| `unexpected quote in unquoted field` | `ab"c` |
| `expected delimiter or line break after closing quote` | `"ab" c` |
| `unterminated quoted field` | the input ends inside quotes |
| `field character limit exceeded` | a field over its limit (a megabyte of characters) |
| `column limit exceeded` | more fields than the limit (4096) |
| `record character limit exceeded` | a record over its limit (four megabytes of characters) |
| `cancelled` | the `stop` closure said so |

An error reads `csv: row R, column C: reason`, both counted from 1; the row
is the record, not the line, so it is right when a quoted field spans lines.
`csv.error_of(err)` gives the parts as a `CsvError?`.

`csv.reader_within(data, sep, stop, field_limit, columns, row_limit)` sets
the limits and takes a `stop` closure, asked before each record and every
1024 characters, that returns true to give up: a Cancel button, a deadline.

## Writing

`csv.write_row(out, cells)` puts one record, ended with CRLF, on the end of
a `std.strbuilder`. Only fields that need quotes get them, so what is read
back is what was written, for fields that are UTF-8: the writer copies a
field's bytes as they are, and the reader refuses bytes that are not UTF-8. `csv.write_row_by(out, cells, sep)` takes another
delimiter. A record has at least one field. A bad delimiter or an empty
record panics, as in `reader`, and leaves the builder unfinished: code that
recovers from the panic still owns it, and frees it with `strbuilder.free`
(not `finish`, which would hand back a partial record).

`csv.write_safe_row(out, cells)` is for a file a spreadsheet will open. It
quotes every field and puts an apostrophe before any a spreadsheet might run
as a formula: one that begins, after any white space or invisible
characters, with `=`, `+`, `-`, `@` (or their full-width forms), a tab or a
line end. **That changes the data**: `-3` is written as `'-3`. Use it for
export to people, and `write_row` for data another program will read.

## Functions

| Function | Returns | |
|---|---|---|
| `reader(data, sep)` | `Reader` | A reader with the default limits |
| `reader_within(data, sep, stop, field_limit, columns, row_limit)` | `Reader` | With limits and a stop of the caller's own |
| `read(&r)` | `(string[]?, string)` | The next record, or `none`; the error, or `""` |
| `error_of(text)` | `CsvError?` | An error's record, field, reason and whether it was a stop |
| `write_row(out, cells)` | | A record on a `strbuilder`, quoted where needed |
| `write_row_by(out, cells, sep)` | | The same with another delimiter |
| `write_safe_row(out, cells)` | | A record for a spreadsheet |
| `write_safe_row_by(out, cells, sep)` | | The same with another delimiter |

A port of [moi-csv](https://github.com/moi-meta/moi-csv) 0.4.0 (MIT,
Copyright (c) 2026 Mohammadreza Hajianpour); see `THIRD_PARTY_LICENSES.md`.
Its reader also takes a port, a piece at a time; this one takes bytes that
are already in memory.
