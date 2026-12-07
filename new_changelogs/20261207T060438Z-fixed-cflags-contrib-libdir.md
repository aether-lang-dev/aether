- **`ae cflags --libs` names the contrib archives' directory.** `make contrib`
  and a release install put `libaether_sqlite.a`, `libsqlite3.a` and the other
  contrib archives in `<libdir>/contrib`, and `ae build`'s own link line had a
  `-L` for it, but `ae cflags --libs` did not: a build of `aetherc` output
  that links a contrib module's `@link` libraries (`-laether_sqlite`) through
  `$(ae cflags)` found nothing. It is named only when the directory exists, as
  on `ae build`'s line (macOS ld warns on a missing `-L`).
  `tests/integration/ae_cflags` checks it both ways.
