- **An array pushed onto a slice of slices builds, and a slice of a
  function's storage handed to a function that keeps it is refused.**
  `rows.push([1.0, 2.0])` on a `float[][]` (or of an array bound to a name)
  emitted C's `{1.0, 2.0}` where a slice was wanted, and did not compile;
  the array is now a slice of it, as in any slice slot. And E0900 now sees
  the views that left a frame through a push onto a module-level slice, a
  push through a pointer, and a call to a function that stores its slice
  parameter where it outlives the call (or hands it to one that does):
  `keep([1, 2, 3])` with `keep(xs: long[]) { kept.push(xs) }` read its rows
  back as stack addresses once the caller returned. The check also no
  longer takes a module function's local for the importing program's
  `var` of the same name.
