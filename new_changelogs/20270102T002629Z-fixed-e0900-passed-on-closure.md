- **E0900 no longer refuses a closure that stores its own parameter when there
  is nothing to slice.** `return H { ask: |done: @keep fn| { w.tell = done } }`
  was "returns a slice of its own storage": a closure that is passed on may be
  called from anywhere, so the check took `done` for a view of the function's
  storage, in a function with no array at all. It now does so only when the
  function, or a closure in it, has an array a slice could view.
