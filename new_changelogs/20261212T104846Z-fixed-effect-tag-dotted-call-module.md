- **`@pure` and `@no_fs` judge a call by the module it names.** Several std
  modules declare the same extern for their own use (`std.file`, `std.fs`,
  `std.os` and `std.json` each declare `string_concat`), and a call bound to
  whichever declaration the program met first. With `std.file` imported
  before `std.string`, `string.concat` in a `@pure` function was read as
  `std.file`'s and refused as reaching `fs`. A call spelled `ns.fn` now
  reaches the module `ns` names; one through an alias of a capability module
  (`import std.fs as files`) is still refused. RexxAE's `make spec` met it in
  every release from 0.809.0 on: 20 of its engine's `@pure` functions were
  refused in any test that imported `std.file` first.
