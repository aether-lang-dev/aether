- **The README and Getting Started give one checked install per
  platform.** Linux, macOS and FreeBSD use `get.sh`, which verifies the
  release; Windows gets PowerShell steps that check the zip against the
  release's `SHA256SUMS` before unpacking it (the README's
  `ae init hello && cd hello && ae run` did not parse in Windows
  PowerShell 5.1), and the manual archive steps unpack only after the
  hash matches. The GCC that `ae` downloads on Windows is about 250 MB,
  not 80. The README is shorter: the source map, the closure modes and the
  config example now live only in CONTRIBUTING and the guides that already
  held them, and it says how releases are cut (a merge goes into the next
  release pull request), as CONTRIBUTING now does too.
- **The C and other languages examples are numbered without a gap.**
  `examples/04-interop/06-java-host` is now `05-java-host` and `07-limits`
  is `06-limits`; `05` had moved to aether-guest-languages with the
  language bridges.
