- **A duplicate-symbol link names the `--extra` file behind it.** When a
  module takes over its own C with `@source`, a program whose `--extra` list
  (or `extra_sources`) still names another file beside that C, defining the
  same symbols, failed with the linker's wall of duplicate symbols and
  nothing pointing at the list or the module. After a failed link,
  `ae build` and `ae run` now name each `--extra` file that sits beside an
  imported module's `@source` file. The same file given twice was, and is,
  compiled once.
