- **A compiled package's enums reach its importer.** A call of an export with
  an enum in its signature was refused (E0302), and one with an array of
  enums, or indexed by one, was left out of the library. The library's
  catalog now records its enums (schema 1.18), so a program uses
  `core.Color.Red` against the library as against the source: in arrays,
  structs, tuples, defaults, bit sets and `match` (#4260). An `ae` older than
  this refuses a library whose signatures or fields name an enum.
- **An enum member's value may name a constant** (`High = FIRST * 4`), in a
  program and in a module. It was an error in the generated C, or an
  undefined variable. An array indexed by an enum also takes its size from
  such a value now; `B = 2 * 4` counted as 0.
