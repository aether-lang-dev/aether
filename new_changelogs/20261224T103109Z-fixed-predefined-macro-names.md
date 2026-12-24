- **A variable called `linux` or `unix` builds.** gcc defines both as `1`
  in its GNU modes on Linux and the BSDs (and `i386` on 32-bit x86), and
  the name went into the C as it was, so `linux = 3` did not compile
  ("expected identifier or '(' before numeric constant"). These names are
  now renamed in the generated C as keywords are. And a quote capturing a
  global with such a name, or a C keyword's (`var short`), takes the
  renamed global's address: it took the name as written and did not
  compile.
