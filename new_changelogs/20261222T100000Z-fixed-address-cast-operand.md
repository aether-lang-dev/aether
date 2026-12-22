- **A cast of a value that is no address is refused wherever it stands.**
  `y = xs as float[]` of a slice was E0200, but `(xs as float[])[1]` was not
  checked and failed in the C compiler ("cannot convert to a pointer type"),
  and `(s as byte[])[0]` of a string compiled and read the string's header.
  Each `as T[]`, `as *T` and `as fn(...)` is now checked once, where it is
  written, and the error names the form to use: `(v as ptr) as T[]` for a
  slice, `(v[0..] as ptr) as T[]` for an array, `s[i]` for a string. An
  indexed cast of an array, which did compile, takes the same form.
  `as T[]` and `as *T` also take a `uint64` that holds an address, as
  `as fn(...)` did (#4168).
