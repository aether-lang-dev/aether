- **Ownership checks use the extern a module calls.** When a module's extern
  shared a name with a function in the importing program, ownership checks
  could use the program function's parameter modes. This blocked `ae check`
  on `std.decimal` when cryptography's libc `free` calls picked up the
  `@keep` parameter of `decimal.free` (#4094).
