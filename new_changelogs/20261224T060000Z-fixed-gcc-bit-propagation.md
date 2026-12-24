- **Programs built with GCC 15 or 16 no longer pass a wrong constant to a
  function.** At `-O2` those compilers can replace an argument that went
  through a clamp (`if n < 1 { n = 1 }`) with the constant another caller
  passes, so two different calls gave one result. `ae`, `ae cflags` and the
  Makefile now give GCC `-fno-ipa-bit-cp`. A program compiled from generated C
  by hand needs the flag too. Clang refuses it: where `ae` drives GCC and
  Clang compiles the C, take the flags from `ae cflags --cc clang` (#4111).
