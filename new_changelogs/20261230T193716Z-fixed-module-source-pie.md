- **A module's C is compiled position independent for a PIE executable.**
  `ae build` links an executable with `-fPIE -pie`, and compiled the
  program's own C with `-fPIE`, but a module's `@source` files (compiled
  apart with that module's flags) without it. Ubuntu's gcc makes PIE code
  by default, so nothing showed there; on FreeBSD the link refused the
  module's objects ("relocation R_X86_64_32 cannot be used against local
  symbol; recompile with -fPIC").
