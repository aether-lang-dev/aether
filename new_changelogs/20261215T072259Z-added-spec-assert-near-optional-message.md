- **`std.spec` compares floats, and its assertions need not repeat the
  case's name.** `spec.assert_near(actual, expected, tolerance, msg)` and the
  fluent `spec.expect_float(v).to_be_near(e, t)` pass when the value is within
  an absolute tolerance and otherwise print `expected E (within T), got A`; a
  NaN is never near anything, an infinity is near itself, and a negative
  tolerance is reported as a mistake in the test. Suites checking money, rates
  and hours had been writing their own helper, and where a float check joined
  others in `assert_true` the values were lost on failure. The message of every
  `assert_*` is now optional: left out, the failure line names the running
  case, so `spec.it("150 grain go in") callback { spec.assert_eq(took, 150) }`
  fails with `150 grain go in: expected 150, got 149` instead of the
  description being written twice.
