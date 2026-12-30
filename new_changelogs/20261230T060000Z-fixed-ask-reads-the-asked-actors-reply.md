- **An ask reads what the actor it asks replies (#4295).** It took its type
  from the first actor of the program that answers a message of that name, so
  with two actors answering one request with an int and with a string, the
  string was read as an int. A handler that replied with two types crashed.
  The reply now says what it carries: a number is converted to the one the ask
  reads, `null`, `none` and `[]` are the zero value of any type, and a reply of
  another type gives the zero value, with `the reply is of another type` as the
  reason in `v, err = actor ? Msg {}`. W1010 warns where that can happen. Where
  the first reply is `null`, the ask has the type of the one with a value: it
  was a `ptr`, and a string replied there leaked.
- **`reply []` compiles.** It has no element type of its own, and failed in the
  C compiler.
