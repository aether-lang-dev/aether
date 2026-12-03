- **A replied value is released once in every shape that uses it.** Three or
  more names after an ask destructure a tuple reply, and each name owns its
  part; two names stay the reply and the reason no reply came, a tuple reply
  whole in the first. A `*StringSeq` reply is the asker's, bound, returned or
  passed on. An ask whose value nothing binds gives it back: a bare `b ? Get
  {}` statement, `_ = b ? Get {}`, and a `string?` reply under `!`, `??`, a
  comparison or a `match`. `_ = f()` of a `*StringSeq` compiles, and a bare
  `f()` statement of one releases it. `reply Item { ... }` in a module's
  actor builds that module's own struct `Item` (#3963).
