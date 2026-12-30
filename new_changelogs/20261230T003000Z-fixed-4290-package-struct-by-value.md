- **A compiled package's structs may hold one another by value again.** An
  importer of a package library was refused (`module 'aebi_pk_core' has no type
  'Model'`) when a struct of the package held another by value, or a function
  passed one, and a second module of the package named it. Since 0.1043.0. A
  type that only a C header defines is still left out, and a call that needs it
  still says which. (#4290)
