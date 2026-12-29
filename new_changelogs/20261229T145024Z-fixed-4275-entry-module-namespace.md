- **A module run or checked as the entry file calls its own definitions ahead of
  an import sharing its last name.** When a module file with an `exports(...)`
  list imported another module with the same leaf (such as `lib/twin/module.ae`
  importing `sub.twin as low` or `std.math`), `module_assign_namespaces` did not
  count the entry file's own namespace and `entry_self_reference` only ran after
  imported lookups, so `twin.grow(...)` silently called the imported module's
  function. Namespace assignment now counts the entry module's leaf, and its own
  definitions win for its own prefix while names it does not define still reach
  the import. (#4275)
