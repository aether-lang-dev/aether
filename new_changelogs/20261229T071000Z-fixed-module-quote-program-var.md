- **A program's `var` no longer reaches into a module's quote.** A program with
  `var frame` could not import a module whose quote has a local `frame`: the
  quote was refused for writing a variable it captures (E0803, #4250).
