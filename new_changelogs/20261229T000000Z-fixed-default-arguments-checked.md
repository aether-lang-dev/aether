- **A default argument is checked where it is written.** One was checked
  only in the calls that took it, so `f(n: int = no_such_name)` compiled
  until a program left `n` out, and was then refused at every such call. It
  is now refused once, at the declaration, whether or not a call takes it.
  A number in a default had no type when it was checked:
  `p: *Point = 1.5 as *Point` was accepted, and `p: ptr = 5 as ptr` was
  refused as "cannot cast unknown to ptr".
- **A call that names its arguments takes its left-out defaults from the
  function's scope**, as a call by position does since #4083. They were
  resolved in the caller's: `lib.f(1, d: 4)` was an error when a default
  named something only `lib` sees, and read the caller's local when it had
  one of that name.
