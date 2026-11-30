- **`ae build --emit=obj --export=<name>` objects link side by side.**
  `--export` was ignored by `--emit=obj` (there is no link step to apply an
  export list), so every top-level function stayed a (hidden) external and
  every object carried the library ABI (`aether_lib_meta`, the
  `aether_<lib>_check` and outcome hooks, the `aether_<name>` stubs): two such
  objects in one program collided at the link, on `aether_lib_meta` if on
  nothing else. With `--export`, the named functions keep external linkage
  with default visibility, every other function is `static`, and the library
  ABI is left out; an `--export` naming no top-level function is an error.
  Without `--export`, `--emit=obj` is unchanged.
