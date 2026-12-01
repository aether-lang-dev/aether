- **`#line N "file"` in Aether source.** A tool that generates Aether (aeb
  rewrites each build file into `target/_aeb/`) says which file and line the
  text after the directive came from, as C's `#line` does for yacc and m4.
  Errors, warnings, the generated C's `#line` (so a C compiler's diagnostic
  and a debugger land there too, `--file-prefix-map` on top), `__LINE__` and
  `__FILE__` give the mapped file and line; columns are unchanged.
  `--emit-deps` still records the file read, and the excerpt under a
  diagnostic is its text. A `#line` in a string, heredoc or comment is text,
  a malformed one is E0100, and `ae fmt` keeps directives at column 0.
  `docs/line-directive.md`.
