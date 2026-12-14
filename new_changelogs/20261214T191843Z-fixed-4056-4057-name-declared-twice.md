- **Two top-level declarations of one name that cannot both stand are a
  compile error (#4056, #4057).** Two structs, messages, bitstructs,
  distinct types or `@c_struct` overlays of one name compiled, the second
  replacing the first, and two of a struct, message, actor, enum, bitstruct,
  sum type, function and `var` of one name failed only in the C compiler.
  Each now gets E0400 at the second declaration, naming the first, as two
  consts do (#3708). A const, a distinct type with the function that makes
  its values, an `extern type` with the struct that completes it, and an
  Aether function named like an extern still compile.
