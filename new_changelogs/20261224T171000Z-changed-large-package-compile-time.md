- **Large packages compile faster.** The compiler looked up structs, modules
  and C symbols by scanning the whole program each time. They are now
  indexed: compiling a 261-module package to C went from 57 s to 21 s on one
  Windows machine, with byte-identical output.
