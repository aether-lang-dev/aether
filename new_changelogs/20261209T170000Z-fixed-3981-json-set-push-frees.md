- **std.json's `set` and `push` declare that they take `value`.** They
  always took it (kept by the container, or freed when the call is
  refused), but their signatures said `value: ptr`, so a read of the value
  after the call compiled and read freed memory. `set`, `push`,
  `object_set`, `array_add` and the raw externs now declare
  `value: @frees ptr`, and such a read is E0903. The C calls
  `json_object_set_raw` and `json_array_add_raw` now free a refused value
  themselves, so the value is taken on every path in one place. To read a
  node once it is in place, fetch it back with `object_get` or
  `array_get`. (#3981)
