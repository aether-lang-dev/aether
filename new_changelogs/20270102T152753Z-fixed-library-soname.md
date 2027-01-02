- **A program that imports a library can be moved with it.** An ELF library had
  no name of its own (`DT_SONAME`), so the program recorded the full path the
  library was built at, and did not start anywhere else, whatever
  `LD_LIBRARY_PATH` said. A library is now named by its file name. One renamed
  after its build is still looked for by the first name, which `ae build` warns
  of.
