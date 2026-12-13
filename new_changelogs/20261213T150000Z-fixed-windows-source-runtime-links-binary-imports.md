- **On Windows, a program that imports a binary library links it when the
  runtime is compiled from source.** `ae build --lib lib app.ae` found
  `lib/libshapes.dll` and wrote its interface, but the link line for a
  runtime compiled from source (any `--trace` build, and every build with
  a GCC on another C runtime than the release's archive, such as a newer
  MSYS2 UCRT64 GCC) left the library off, and the link failed with an
  undefined reference to each `aether_<lib>_*` the program calls. The DLL is
  linked and copied beside the program, as against the archive.
