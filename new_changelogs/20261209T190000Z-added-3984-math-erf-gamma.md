- **std.math has the error and gamma functions.** `math.erf`, `math.erfc`,
  `math.tgamma` and `math.lgamma` (C99 7.12.8), libm's, with their poles,
  overflow and infinities stated and tested to 1e-15 relative against
  values computed to 800 digits. `erfc` keeps the far tail (`erfc(10)` is
  2.09e-45). `tgamma` is +inf from 172 up on every platform: MinGW-w64's
  libm returns NaN there. `lgamma` uses `lgamma_r` where the platform has
  it, so it does not race on `signgam`. (#3984)
