- **A library's catalog records the value of a constant written over other
  constants.** `const DERIVED = BASE + 1` was recorded with the value `""`,
  since only a literal initializer was rendered, so a binary importer of
  the library had no value for it. The value is now the initializer folded
  as the compiler folds a constant, the constants it names replaced by
  their own values (`11` here); an operator the compiler leaves to the C
  compiler, such as a shift, still records `""`, as docs/emit-lib.md says.
