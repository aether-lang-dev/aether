- **A library's `builder ... with <factory>` makes its config with that
  factory when imported.** The catalog recorded no factory and the stub `ae`
  writes for a binary import declared the builder without one, so a call
  made a map and the block's calls, casting `_ctx` to the factory's object,
  crashed (Ae3D's `hudvg.draw` in `list_add_raw`). The catalog (schema 1.13,
  `closure_factories`, with the `builder_factory` duty an older `ae` refuses
  on) names each builder's factory, and the stub declares `with <factory>`;
  a builder whose factory the library does not export is left out with a
  warning. From source too, a block left before its builder ran released
  its config through the factory's `<stem>_free` only when something else
  called it: the prune dropped it otherwise, and it is kept with its
  factory now.
