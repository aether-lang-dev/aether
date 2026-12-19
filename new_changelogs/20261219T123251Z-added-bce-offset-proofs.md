- **Bounds proofs for offsets and strided records.** A guard
  `at >= s.len - C` (or `at < s.len - C` in a `requires`), with
  `at >= 0`, now proves `s[at + k]` for `0 <= k <= C`; the limit may also
  be a parameter or a struct-value field. `j >= s.len / W` proves
  `s[j * W + k]` for `k < W`, as a loop to `s.len / W` already did. A
  record view `r = xs[at..at + C]`, or `xs[A..B]` with constants, has
  length `C` (`B - A`), so its constant indexes need no check. Functions
  holding a sub-slice of a slice now get these proofs too: the
  `defer __slice_drop` the ownership pass adds no longer counts as
  aliasing. `at + C >= s.len` stays checked: `int` wraps, so that guard
  can pass for an `at` near the largest `int`. These are the shapes
  ae3d's strided records and poses can move to
  (aether-lang-dev/ae3d#1607).
