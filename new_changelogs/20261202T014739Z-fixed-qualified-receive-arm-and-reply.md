- **A receive arm and a reply name a module's message with its module too.**
  `notes.Ping() -> { ... }` in a receive did not parse ("Expected ARROW, got
  DOT"); it now matches as `Ping() ->` does. `reply notes.Pong { v: 9 }`
  was read as a struct value, where `reply Pong { v: 9 }` gives the asker
  the reply's first field; it now means the same. No program relied on the
  struct: a reply carrying a struct value, qualified or not, is refused by
  the C compiler (on 0.959.0 too). A reply of a module's plain struct,
  `reply geo.Point { ... }`, is parsed as it was (#3950 follow-up).
