- **One runtime archive per compiler and flags, whatever a program imports.**
  A build that compiles the runtime from source (a compiler on another C
  runtime, `--trace`) caches it as an archive, but it compiled and keyed it
  with the program's module flags too: the `@c_include` directories and the
  `@cflags` / `@pkg_config` flags of everything the program imports. Every
  set of imports built its own archive, byte-identical to the others: about
  140 core-seconds each on Windows, eight or more times per CI leg for
  aephysics. The runtime takes only the toolchain's flags and the build's
  now, as `libaether.a` does, and a module's flags reach only its own sources
  and the program's C (#4155).
