- **`ae cflags --cc <compiler>` on Windows asks that compiler about
  `-Wa,-muse-unaligned-vector-move`.** It asked the gcc on PATH, so a build
  with Clang was given an assembler option Clang refuses. A Clang build with
  AVX on is also no longer warned about a GCC stack bug.
