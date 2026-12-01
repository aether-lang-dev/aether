- **A bare function name a `hide` or `seal except` declines is reported as
  hidden (E0304), not undefined (E0301).** `import std.os (system)` and then
  `system("true")` under `seal except println` said "Undefined function
  'system'", which sends the reader looking for a typo; a qualified
  `os.system` already said it was hidden. Now a selective import's binding
  (`'system' of module 'std.os' is hidden in this scope`, and under an alias
  `'sh' of module 'std.os'`), a file-level function and an extern are all
  E0304, and a name that resolves nowhere is still E0301 inside a seal. aeb,
  which seals every build file, keys its "declare it in the entrypoint" hint
  on E0304. The reference card in `docs/hide-and-seal.md` said a hidden
  prefix was reported as E0301; it is E0304, and the card now says so.
