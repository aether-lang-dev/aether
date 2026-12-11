- **Two modules may bind one name with `@extern`.** When `pa.one` bound
  `__x` to C's `abs` and `pa.two` bound `__x` to `toupper`, both modules'
  calls of `__x` went to whichever binding the program met first: the merge
  named each binding `<ns>___x` but left the modules' own calls bare. They
  are renamed now, as calls of a module's functions are. A package library's
  stubs met this at once, every module's export wrapper calling its
  `__aex_<name>`: Ae3D's `inflate.gzip` called `deflate.gzip`.
