- **The Windows CI legs split the test sweep three ways.** `Windows / GCC
  (MSYS2) [2/2]` reached its 30 minute cap and was killed on every main run
  from 2026-12-08, while `[1/2]` took 16 to 26 minutes, and UCRT64's `[2/2]`
  took 30 of its 35. Both legs now run three jobs, `[1/3]` (`make ci` with 4
  of 20 shares of the sweep) and two `make ci-sweep` jobs with 8 each, at
  about 21, 19 and 19 minutes. `tests/sweep_weights_windows.txt` is
  regenerated from run 47942116421: the tests cost 8172 s there against
  the old file's 4665 s, so the split by cost had drifted (#2757, #3601).
