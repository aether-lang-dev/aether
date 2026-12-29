- **A re-export comes from the import that names it.** A module with
  `import ui`, `import jobs (undo)` and `exports (undo)` passed on `ui`'s
  `undo` when `ui` exported one too, because the first import that exported
  the name was taken. The consumer silently ran the wrong function, or was
  refused when the arguments differed. The import that picks the name now
  wins, then a glob import, whatever the order; constants follow the same
  rule. With neither, it is still the first import that exports the name.
