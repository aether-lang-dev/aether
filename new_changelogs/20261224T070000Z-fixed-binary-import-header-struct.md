- **A program that imports a library no longer fails to build on a function it
  does not call, when that function takes a pointer to a C header's struct.**
  The library's interface named the struct and nothing in the program declared
  it, so the C compiler stopped at "unknown type name". The pointer is now
  `ptr` there; a program that imports the header's module keeps the typed
  pointer (#4196).
