- **docs/runtime-optimizations.md states what C compilers do with a counting
  loop as measured.** It said clang cannot collapse a loop over a variable
  bound; clang 21.1.0 collapses every shape the page lists at `-O2`, and gcc
  16.2.0 collapses the constant ones and keeps a loop for the linear, scaled
  and mixed ones. Both tables now hold those results (#3964).
