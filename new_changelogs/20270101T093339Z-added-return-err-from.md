- **`return E from f` returns an error across several calls.** It ends the
  innermost active call of `f` with `E`; each function in between is left as
  one that failed (its defers run, `defer catch` among them, and what it owns
  is released), so a helper deep in a parser needs no error result of its
  own. Every call that may leave this way must be made inside a call of `f`,
  over direct calls within one module; any other, through a closure, a `fn`
  value, an actor's handler, a `defer` or an export, is E0907, which names
  the call path. `ae check` lists the functions that return through each
  target. No unwinding: such a function takes one hidden pointer, and a
  program without the form pays nothing. `std.msgpack`'s decoder uses it: 98
  lines shorter, its compiled decoder 7.9 kB where it was 26.2 kB, and
  unpacking and freeing a document takes 28% less time.
