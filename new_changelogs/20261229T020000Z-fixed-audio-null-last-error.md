- **`std.audio`: a setting refused for a null source or group says so in
  `last_error`** (`filter`, `tap`, `tap_filter`, `group_filter`, `pitch`,
  `looping`, `fade_ms`, `seek_ms`). They returned false and left the last
  error as it was.
