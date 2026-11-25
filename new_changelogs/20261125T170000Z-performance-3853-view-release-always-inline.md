- **A view's release is inline everywhere, large functions included
  (#3853).** 0.944 put the flag test first in `aether_slice_unref`, but
  `aether_slice_release` (the take of the place, then the unref) stayed a
  plain `static inline`, and in a program of any size GCC left it out of line
  in large functions: aephysics' collision and solver routines, which
  release three views (`ptr as T[]`) at each of their returns, called it from
  every one of them (about 1% of a physics step). The release is now always
  inline, and for an uncounted slice (a view, a parameter, a slice of a
  slice, the empty slice) it is the flag test and the clearing of the place;
  a slice that holds a reference keeps the unref of 0.944 (a reference that
  is not the last is a load and a store, the rest one cold call). A program
  of ten routines with four
  views and thirty returns each made 40 calls to `aether_slice_release` at
  -O2 on 0.945.0 and makes none now (`slice_view_release_inline`).
