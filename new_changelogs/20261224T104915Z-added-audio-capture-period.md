- **`std.audio` records, and says how much the device takes at a time.**
  `capture_open` / `capture_read` / `capture_close` take frames from an
  input on a ring its thread fills (`capture_devices`, `capture_channels`,
  `capture_available`, `capture_overruns`), and `capture_taken_at` with
  `stream_heard_at` line a recording up with what was playing.
  `set_period(ms)` / `period()` choose the device's period before `open`.
