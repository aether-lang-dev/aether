- **`ae build --units=<n>` compiles the generated C on several cores.** The C
  of a program or library is one file, so a C compiler used one core for it:
  88% of the build of a 253-module package. With `--units=<n>` (or `auto`)
  the file is compiled as `n` units at the same time and linked. The default
  is one unit, as before (#4174).
