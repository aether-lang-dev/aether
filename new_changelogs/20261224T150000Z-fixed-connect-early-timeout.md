- **A connect waits its whole budget.** `tcp.connect_until` could report
  `connect timeout` a millisecond before its deadline on Windows, where the
  wait may wake early, and on POSIX each signal started the budget again.
  The wait now goes by the clock, so a deadline is reported as
  `deadline exceeded` and a timeout is neither short nor extended.
