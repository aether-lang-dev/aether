- **`ae check` reports every error `ae build` does.** It stopped before the C
  is generated, where some errors are found, so it said `OK: no errors` to a
  file the build then refused, such as one local bound to a struct in a
  branch and to an int in a loop. It now generates the C and drops it. The
  extra step takes a few milliseconds for most files (#4251).
