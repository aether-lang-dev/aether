- **One export that passes a C header's struct by value no longer breaks every
  importer of a compiled package.** A program that does not have the header's
  module got an error in the library's generated interface, whichever function
  it called. That export is now left out for it, and a call of it says which
  type is missing (#4112).
- **`ae check` and `ae inspect` read a compiled package as `ae build` does.**
  The check reported errors for a package's C header types that the build
  accepts, and the inspection called the import unresolved.
