- **An actor or a message from a module is named with its module in spawn,
  send and ask.** `spawn(notes.Notes())` stopped with "Expected LEFT_PAREN,
  got DOT", `ref ! notes.Hi {}` was read as the postfix unwrap and `ref ?
  notes.Ping {}` as a ternary, so a program that moved its actor into a
  module had to switch to the bare names in exactly these places. The three
  forms and `try_send(ref, notes.Hi {})` now take `mod.Name`, through an
  alias too (`import notes as n`), and the qualifier is held as a type's
  is: a module the file imports that defines and exports the name (#3950).
