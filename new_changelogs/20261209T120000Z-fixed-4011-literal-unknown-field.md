- **A struct or message literal that names a field its type lacks is an
  Aether error.** `Add { m: 1 }` for `message Add { n: int }` compiled and
  set `n`, since a one-field message is built positionally; any other such
  literal failed in the C compiler, at the generated C ("'P' has no member
  named 'y'"). It is now E0200 at the field, listing the declared fields
  and suggesting a close spelling. For a field a struct gains through
  `using`, the help shows how a literal sets it: `B { inner: In { x: ... } }`
  (#4011).
