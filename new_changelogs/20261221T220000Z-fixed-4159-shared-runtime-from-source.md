- **`--shared-runtime` holds when the runtime is compiled from source.** A
  build whose compiler is refused `libaether.a` (another C runtime or
  mingw-w64, as MSYS2 UCRT64 is with the Windows release) or that runs with
  `--trace` linked a static runtime from source and ignored
  `--shared-runtime`: a library and the program importing it each had a
  runtime of their own (scheduler, config, the program's arguments), which
  the flag exists to make one. Such a build now links a shared runtime built
  from the same sources, once per compiler and kept in the build cache, so
  the library and its programs share it (#4159).
