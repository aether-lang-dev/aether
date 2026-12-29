- **A module file run or checked directly takes its own structs and enums for
  its own.** Under the module's own prefix (`twin.Point`, `twin.Color.RED`),
  and beside an import with the same last name, they were the import's: the
  enum gave the import's value with no error, and the struct was refused. The
  enum was refused without such an import too. Both now give what they give
  when the module is imported. (#4284)
