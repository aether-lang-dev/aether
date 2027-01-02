- **A function named like anything in the C headers compiles.**
  `daylight(x: int)` met `<time.h>`'s variable ("redeclared as different kind
  of symbol"), as did `timezone`, `optarg`, `nice`, `likely` and `stdin`; others
  failed on one platform only, such as `mergesort` and `encrypt` on macOS and
  `strrev` on Windows. Every such name from the glibc, macOS, FreeBSD and
  MinGW-w64 headers is now emitted with the `ae_` prefix that `index` and
  `remove` already had, on every platform. A `--emit=lib` library still exports
  the function as `aether_<name>`.
