- **A module-level `var` or `const` named like a C library function
  builds.** `var index = 3` was emitted as `static int index`, beside
  <strings.h>'s `index()`, and the C compile failed ("redefinition of
  'index' as different kind of symbol"); `var clock`, `var remove` and
  `const abs` the same. The program's own globals on the C library list
  are given C names of their own (`ae_index`), as its functions of those
  names already were.
