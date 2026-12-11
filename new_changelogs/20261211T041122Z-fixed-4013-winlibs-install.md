- **`ae`'s compiler install on Windows reports a failed extraction.** With
  PowerShell 7 installed, its module path reached Windows PowerShell 5.1,
  whose `Expand-Archive` then failed, and the install script went on to
  print "GCC ready." with nothing extracted. The scripts now run with
  PowerShell's module path cleared and `$ErrorActionPreference = 'Stop'`,
  extract to a staging folder moved into place only when complete (a
  half-extracted remnant is replaced), and the compiler fingerprint no
  longer tries to start a `gcc.exe` that is not there, which printed
  "could not start gcc.exe" three times on a machine with none (#4013).
