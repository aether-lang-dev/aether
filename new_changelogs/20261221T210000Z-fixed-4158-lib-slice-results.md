- **A compiled package's export can return a slice.** `--emit=lib` left
  every export returning `T[]` out of the library with a warning ("returns
  a type that isn't representable"), so an importer of the package library
  had no such function (E0301): aephysics had 20 of them, hull points and
  planes and mesh vertices among them. A slice result now crosses as the
  `AetherSlice` itself, as a slice parameter has since #4100, length and
  reference mark included, and the interface `ae` writes declares it
  `-> T[] @aether`, the new result attribute for an extern that returns the
  slice itself. A library with its own runtime is refused at the import for
  such an export, naming the `--shared-runtime` rebuild: a buffer's count
  is that runtime's (#4158).
