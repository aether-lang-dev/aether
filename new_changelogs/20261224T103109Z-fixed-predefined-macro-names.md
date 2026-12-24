- **A variable called `linux` or `unix` builds.** gcc defines both as `1`
  in its GNU modes on Linux, and the name went into the C as it was, so
  `linux = 3` did not compile ("expected identifier or '(' before numeric
  constant"). These names, and the other targets' (`i386`, `sun`, `sparc`,
  `mips`, `vax`), are now renamed in the generated C as keywords are.
