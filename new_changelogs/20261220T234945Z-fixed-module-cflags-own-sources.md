- **A module's `@cflags` reach its own `@source` files, not every
  module's.** They went on the program's one compile line, so one module's
  flag compiled every other module's C: `@cflags("-fobjc-arc")` for one
  module's Objective-C failed another's manual retain/release `.m` with
  "ARC forbids explicit message send of 'autorelease'", and a `-D` or `-std=`
  meant for one file reached them all. When a module declares `@cflags` or
  `@pkg_config`, each module's `@source` files now compile apart with their
  own module's flags (the compiler writes one `// aether-source-flags:` line
  per file), natively and in cross builds; the generated C still takes every
  module's flags, since it compiles their `@c_include` headers. Programs
  whose modules declare none build as before.
