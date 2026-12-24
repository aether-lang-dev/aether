- **`--units` on Windows: builder blocks and callbacks shared between units.**
  Three failures, all only in a program built as units with a MinGW GCC. A GCC
  with emulated TLS did not assemble the builder blocks' stack ("invalid
  operands for `*'"). GCC 16 with native TLS compiled it to read the wrong
  memory at `-O2`, so a block's settings were lost without an error. And with
  binutils 2.45 a `@c_callback` used from another unit was undefined at the
  link. (#4202)
