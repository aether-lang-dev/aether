- **A program that imports a compiled library can be built for another
  machine.** `ae build --target=aarch64-linux app.ae --lib arm` said
  `unresolved import`, since `ae` read a library's interface by loading it,
  and the library was not on the link. Every library now carries its interface
  as text too, which `ae` reads from the file; `ae lib-info` uses it for a
  library this machine cannot load. Libraries built by an older Aether have to
  be rebuilt before such an import. The program looks for the library beside
  itself. A cross-built DLL also exports the helper functions an importer
  calls, which it left out.
