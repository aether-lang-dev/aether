- **The C `aetherc` emits now depends only on the source, not on where it
  was compiled or for which target** (#3890), so a mirror of each release's
  generated C can be regenerated and compared by anyone:
  - **`--file-prefix-map=OLD=NEW`** works like gcc's. A source path starting
    with OLD is written with NEW in its place, everywhere the C carries one:
    `#line`, `__FILE__`, bounds-check messages, the `aether-include` and
    `aether-source` header lines, and the `--emit=lib` describe tables and
    JSON catalog. A program compiled by absolute path from another
    directory, against a stdlib installed elsewhere, gives byte-identical C.
  - **String literals are named by a hash of their content**
    (`_ae_slit_31c5f470214e1c5a`) instead of their position (`_ae_slit_165`).
    Adding one literal no longer renames every later one. A one-line change
    to a test program used to change 63 lines of its C and now changes 1.
  - **`path.list_separator()` / `fs.path_list_separator()`** return the
    separator between entries of a PATH-style list: `":"` on POSIX, `";"` on
    Windows. `tls13_client` now splits `SSL_CERT_DIR` with it instead of a
    `when target.os`. That was the only place shipped code made the
    generated C differ by target, and with it gone the stdlib's C is the same
    for all eight release targets. Before, the Linux and Windows C of the
    whole stdlib differed by 2,718 lines.
  - **`make check-emitted-c`**, a new stage of `make ci`, holds both
    properties. It compiles the whole stdlib as one package library
    (`--emit=csrc --lib-package=std`: 10 MB of C that compiles with `-Wall`
    and links) and every example, from a second directory and for every
    target, and fails on any byte difference.
