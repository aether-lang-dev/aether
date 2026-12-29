### Fixed

- **The build cache no longer hands back a program built from other sources
  than it reports (#4269).** Two `ae build` or `ae run` of one source at the
  same time, with different `AETHER_LIB_DIR` or `--lib` directories, shared
  one list of dependencies, so a program could be stored under the other
  build's: an edit to a module was then a cache hit on the old program. Each
  build now keys on its own list. A module or C file edited while a build ran
  could be stored under the wrong key as well; such a build now stores nothing.
- **Building one source in turn with two sets of lib directories hits the
  cache.** Each build used to replace the other's list, and both missed every
  time.
- **A source whose module dropped its `@pkg_config` is cached again.** With
  the package uninstalled, every later build of it compiled from scratch.
