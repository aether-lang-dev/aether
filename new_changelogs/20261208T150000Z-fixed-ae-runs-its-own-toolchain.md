- **An `ae` beside a whole toolchain runs that toolchain.** `install.sh`
  sets `AETHER_HOME`, and `ae` looked there before looking beside itself,
  so a release unpacked anywhere else and put first on `PATH` compiled
  every program with the older install's `aetherc` and runtime, with only
  a version-mismatch warning to show for it. An `ae` whose own prefix
  holds `aetherc` and `lib/aether` or `share/aether` now uses them; the
  `ae` inside `AETHER_HOME` still follows it, so `ae use` works as before.
  On Windows, the "compiler not found" message gives the PowerShell form
  of setting `AETHER_HOME` as well as cmd's.
