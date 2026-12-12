- **A package library may have one struct name in two of its modules.** An
  `--emit=lib --package` build gave every struct a module exports its plain C
  name, so two modules each with a `Weather` (or a module and the physics
  package it builds with) were E0200, "defined differently in two modules",
  and the library could not be built: Ae3D stopped there with twelve. Each
  struct of a package module is now named by its module's path, as its
  functions are (`ae3d_core__Model` beside `aether_ae3d_core__model_new`).
  The catalog (schema 1.12) records each struct's module and source name,
  and an importer declares it in its own module's stub, under the name the
  source gives it, so a program still writes `core.Model`; a stub that uses
  another module's struct imports that module's stub, which `ae` writes if
  the program does not import it. A 1.12 library names the
  `module_structs` duty, so an older `ae` refuses it rather than misreading
  it. A single-module library is unchanged.
