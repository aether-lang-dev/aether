- **A qualified name is the module the import names.** With `import std.math as
  sm` and `import shapes.math (vec3)`, `sm.sqrt` was looked up in
  `shapes.math`, and where both modules export the name the wrong function was
  called and nothing was said. `import std.math` beside `import shapes.math
  (vec3)` had the same fault. The prefixes a file writes are now resolved
  once, together. Where two imports write one prefix and both export the name,
  the module imported whole is meant, ahead of one imported for selected names
  (#4259).
- A module reaches itself by its own name also when another loaded module ends
  the same way, and a local with a field spelled like a function of the module
  it is named like is read as the local (it was an undeclared name in the C).
