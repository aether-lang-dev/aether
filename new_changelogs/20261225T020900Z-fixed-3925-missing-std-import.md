- **Calling a std module without importing it names the import.**
  `json.parse(...)` in a file without `import std.json` said "check function
  name spelling", and then reported a second error, that the call "returns
  'unknown', not a tuple". The help line now names `import std.json`, and a
  destructure whose right side is already an error adds none of its own
  (#3925).
