- **A string stored through a view derived from C memory gives C its
  characters.** `(p as string[])[i] = s` stored `s`'s characters, but a
  sub-slice of that view (`(p as string[])[0..n][i] = s`), or a local bound
  to the view or to a sub-slice (`v = (p as string[])[0..n]`, `v[i] = s`),
  stored the counted string object, so C read its header where it looked
  for characters (ae3d's `vkCreateInstance` failed with
  `VK_ERROR_INCOMPATIBLE_DRIVER`). All of them now store the characters,
  and the E0902 lifetime checks apply to all of them. A program that used
  such a local as storage that keeps its strings gets E0902 for strings that
  don't outlive C's reads; use `make([]string, n)`, or
  `(p as ptr[])[i] = string.keep(s)` with `string.release_kept`.
- **Reading a field no longer costs a same-named local view its bounds
  proof.** In `n = (c as int[])[0..4]; return n[0] + p.n`, the prover took
  the field read `p.n` (or a struct literal's `n:`) as a rebinding of the
  local `n` and kept the check on `n[0]`. Renaming the local removed it.
