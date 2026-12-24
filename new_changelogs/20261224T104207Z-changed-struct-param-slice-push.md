- **A push into a slice field of a struct parameter is refused (E0901).**
  `add(l: Lane) { l.xs.push(1) }` built without a word and the push was
  lost: `l` is a copy of the caller's struct, and its slice shares the
  caller's buffer, so the caller's length never changed and the buffer
  could move under it. It is now refused, as a push to a slice parameter
  already was; take the struct as `l: *Lane` to change the caller's.
  `append` and `free` on such a field are refused the same way.
