- **A dependency's `[patch]` to an empty submodule gives way to the installed
  package.** A forge's archive leaves a submodule's directory empty, so two
  packages from `ae add` that each patch a third to their own `deps/`
  submodule stopped the build with "resolves to two places". A dependency's
  `[patch]` now counts only when its directory holds an `aether.toml`, and the
  build says when it does not. The project's own `[patch]` is unchanged.
