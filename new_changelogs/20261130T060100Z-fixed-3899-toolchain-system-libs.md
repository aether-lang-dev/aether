- **The macOS release `ae` and `aetherc` start without Homebrew.** Both
  loaded Homebrew's libnghttp2, brotli, openssl@4, pcre2 and zstd by
  absolute path, so on a Mac without those formulae they aborted at launch
  ("dyld: Library not loaded"), and `ae upgrade` switched to them anyway.
  Neither calls any of them: aetherc linked the whole stdlib, and ae the
  stdlib's library list, which macOS's linker keeps whether or not anything
  calls it. The toolchain binaries now link only the system's libraries,
  aetherc only the std code the compiler uses, and the release checks with
  `otool -L` that the shipped macOS `ae` and `aetherc` load nothing outside
  /usr/lib and /System. `ae version install` (and so `ae upgrade`), get.sh
  and install.sh refuse a toolchain that does not start on the machine,
  saying what it printed and, for a binary that loads Homebrew libraries,
  the `brew install` line; nothing is switched or left installed.
