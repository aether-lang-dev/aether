- **A second trailing block is explained.** `f() callback { … } callback
  { … }` was refused with "'callback' is a reserved keyword … rename it",
  which was no help. It now says a call takes one trailing block and how to
  pass the other closure: `f(|| { … }) callback { … }`.
