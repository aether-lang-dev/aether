- **GCC on x86-64 can overlap successive signed remainder calculations.**
  For fixed loops such as `x = (x * 17 + i) % 1009`, the compiler can
  start the next multiply while the previous quotient is being computed.
  It keeps the first multiply's wrapping behavior and uses the ordinary
  loop when a later dividend could overflow. Coverage reports also keep
  loop setup, closure creation and return cleanup from marking skipped
  loop bodies as executed.
