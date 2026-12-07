- **A struct with a distinct-typed field crosses a binary library.** The
  `--emit=lib` catalog left such a struct out ("a field's type has no source
  spelling"), with every export that takes or returns it losing its source
  signature, so a library exporting, say, a panel that holds `Widget`
  handles could not hand it to an importer. The catalog now spells a
  distinct type as its base type (`Handle`, distinct `int`, as `int`): the
  same C layout, and the importer could not name the distinct type without
  its definition. `tests/integration/binary_import_distinct`.
