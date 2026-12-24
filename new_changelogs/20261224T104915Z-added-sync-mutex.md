- **`std.sync` has a mutex** (`mutex_new`, `mutex_lock`, `mutex_unlock`,
  `mutex_free`) for state two threads take turns with when one of them is
  not an actor and cannot wait for a message, such as an audio thread
  sharing a player with a window. Actors remain the way to coordinate
  mutable state.
