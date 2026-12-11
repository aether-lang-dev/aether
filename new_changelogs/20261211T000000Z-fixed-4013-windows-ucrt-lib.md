- **The Windows release links with the compiler `ae` installs, OpenSSL and
  zlib included.** With no gcc on PATH, `ae` installs WinLibs (UCRT), which
  refused the release's MINGW64 (msvcrt) `libaether.a` and ships no OpenSSL
  or zlib: every first build compiled the runtime from source (20 s here),
  `std.zlib` answered "zlib unavailable" and TLS was only the pure-Aether
  client and server. The zip now carries `lib/ucrt/`: the runtime, the
  contrib archives, OpenSSL 3.6.5 and zlib 1.3.2, built by that compiler
  (pinned digests, `scripts/build-windows-ucrt-deps.sh`,
  `scripts/stage-windows-ucrt.sh`). `ae` takes another C runtime's archive
  when the compiler refuses the first, and `ae cflags --libs` names the same
  one. The first build now takes 1 s with zlib and OpenSSL in the program;
  `lib/ucrt/` adds 10.4 MB to the zip. A CI leg builds the release zip and
  checks this with that compiler on every PR (#4013).
