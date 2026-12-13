- **A single-module library's function taking `_ctx: ptr` first is an
  ordinary export, not a builder.** The `--emit=lib` catalog recorded every
  such function as a `builder` closure too, so the stub `ae` writes for a
  binary import declared both an extern and a builder of that name, and a
  block's `canvas.box(2)` failed to type-check (E0200). A package library
  did not do this. Only `builder` functions are recorded as builders.
