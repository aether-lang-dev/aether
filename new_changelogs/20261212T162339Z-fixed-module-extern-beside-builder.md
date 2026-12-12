- **A module's extern is not another module's builder of the same name.**
  Builder-style functions (first parameter `_ctx: ptr`) are registered by
  name, so a builder `log(_ctx: ptr, s: string)` in one module made every
  bare `log` a builder call, the `extern log(x: float)` another module binds
  included: that module's `log(far / near)` was emitted as
  `log(_aether_ctx_get(), far / near)` and the C compiler refused it. A call
  that reaches an extern in its own scope now takes that extern's
  parameters. Low Water's Aether port met it with a crew log beside
  `ae3d.lightgrid` (its GAPS.md row 7) and renamed its function meanwhile.
