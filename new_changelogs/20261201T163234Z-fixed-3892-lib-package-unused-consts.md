- **A package library's C defines only the module constants it names.**
  With `--lib-package`, every constant of a package module was a file-scope
  `static const` whether any function named it or not, since the catalog
  records each value as text: the stdlib built as one package library had
  112 statics nothing referenced, `-Wunused-const-variable` under `-Wall`,
  so it could not be built with `-Wall -Werror`. Such a constant now stays
  in the catalog and gets no static. The sweep also names a constant only by
  its merged name or the name its module declared it by, not by any `_`
  tail of it or a string literal's text, which kept the last 12; the stdlib
  package library now compiles with no warning under gcc `-Wall` (#3892).
