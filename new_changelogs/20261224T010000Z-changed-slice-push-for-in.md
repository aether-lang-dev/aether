- **`push` on a slice is about twice as fast, and `for x in xs` has no bounds
  check.** `push` worked out the capacity again on every call; it now writes
  the element in place when there is room (#4185). A loop over a slice reads
  only indices below its length, so the check is gone (#4186).
