- **A closure with no result, called as a statement through an untyped
  `fn`, is called through its own function type.** `call(f, i)` for
  `f: fn`, its result unread, went through an `int`-returning C function
  type, while a closure with no result is defined returning `void`: C
  leaves the call undefined and clang's `-fsanitize=function` stopped on it
  (std.bytes.cursor's `build` takes its `drop` as a typed `fn(ptr)` because
  of it). Each closure and function of another C result that the call may
  reach now gets its own branch, as one whose arguments need converting
  already did.
