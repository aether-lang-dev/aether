- **A message is a value.** `a = Add { n: 2, s: "hi" }` gives `a` the
  message's type: `a.n` reads a field, and `c ! a`, `try_send(c, a)`,
  `c ? a` and `reply a` send it. It is copied, passed, returned, stored in a
  struct or an array and released like any struct value; a send reads its
  fields, as `c ! Add { n: a.n, s: a.s }` does, so a string is copied into
  the message and `a` keeps its own. The literal's fields are checked where
  it is written. A value computed inside an expression is bound first
  (`m = make()`, then `c ? m`), and a message with an owned field is still
  built where it is sent, because an owned value is moved, not copied
  (#4018).
