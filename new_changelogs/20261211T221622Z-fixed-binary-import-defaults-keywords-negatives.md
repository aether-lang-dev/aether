- **An export's defaults, a keyword parameter name and a negative constant
  reach a binary importer.** A library's catalog recorded a parameter's
  name without the backticks the source escaped it with (`state`), a
  negative constant's value as "" (`-1` is a minus over a literal, which
  the fold left alone), and no defaults, so the importer's stub did not
  parse, or the program had to pass every argument. The stub now escapes
  every parameter name, the catalog records a negative number, and a
  default that is or folds to a literal goes into the source signature
  (`density: float = 1.0`), the stub declaring the extern without it and a
  wrapper with it. A constant still recorded as "" is left out of the stub
  rather than written as `const NAME =`. A package library also stops
  exporting a private function whose module lists only its
  `<module>_<name>` wrapper (Ae3D's `engine.motion_blur_share`): both
  answered to one short name, E0305.
