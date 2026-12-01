- **A value of one enum no longer passes where another enum goes.** C
  converts any enum to any other, and the argument rule took what C passes,
  so `takes_suit(Color.Blue)` compiled and `takes_suit` read a `Suit` no
  member holds (a `match` on it fell through). Two enums are now nominal at
  an argument, in a plain, method-call, module-qualified or extern call and
  into an optional of one, as they already were at a binding, a field and a
  return: "expected Suit, got Color; two different enums never convert",
  with the conversion through the number, `(c as int) as Suit`, named in
  the message (#3906).
