- **A record whose ends are expressions has a known length.**
  `r = v[i * 8..i * 8 + 8]` has length 8, so `r[0]` through `r[7]` need no
  check, as they already didn't when the start was a plain name (found in
  ae3d). Ends that differ, call something or read a module global keep it.
