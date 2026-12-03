- **A call to a std capability extern counts as that capability again.**
  The checker rewrites `fs.file_exists(p)` to the extern's C name, and once
  the purity and effect walks ran after checking (#3900) that call had no
  namespace left to read: `__pure` called a function that reads the
  filesystem pure (0.959.0 said impure), and so its callers and a module
  function doing the same. The walks now judge a call by the module that
  declares what it resolved to, directly, through a std wrapper or from a
  module's body, in `__pure`, `--emit=effects` and the effect tags, which
  now also refuse a `@no_fs` function calling such an extern (accepted on
  0.959.0 too). A call through a value stays no call of the function of
  its name (#3900).
