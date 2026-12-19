- **A view of a raw pointer is made with no check when its range is
  proven.** `(p as T[])[lo..hi]` checks only `0 <= lo <= hi`, and that
  check is now dropped when constants or the guards in force prove it:
  a guard on `hi` itself, or `0 <= i < hi`, which shows `hi >= 1`. An
  accessor such as `if i < 0 || i >= b.count { return 0.0 }` then
  `s = (b.data as f32[])[0..b.count]; return s[i]` now satisfies
  `@checkfree` (aether-lang-dev/ae3d#1607). With nothing known of `hi`
  the check stays, and `--bce-lines` reports a proven view as elided.
