- **A runtime compiled from source links std.sandbox and std.http
  (#4012).** When `ae` compiles the runtime from source instead of linking
  libaether.a (a `--trace` build, or on Windows the GCC `ae` downloads,
  which refuses the release's msvcrt archive), `aether_sandbox.c` compiled
  to nothing, because the Makefile's `-DAETHER_HAS_SANDBOX` was not passed.
  A std.http import also added the toolchain's OpenSSL flags, which that
  runtime does not use, and the link failed with "cannot find -lssl" on a
  machine without OpenSSL. On a fresh Windows install, the three sandbox
  examples and six std.http and cryptography examples failed this way. The define is now passed, and each
  optional library (OpenSSL, zlib, nghttp2, brotli, zstd) stays on the link
  only where it links, so a module that calls one itself still gets it.
