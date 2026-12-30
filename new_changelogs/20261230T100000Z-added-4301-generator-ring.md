- **`std.audio`: a generator's ring can be short.** `generator_open(rate,
  channels, fill, state, ring_frames)` says how many frames may stand made
  ahead. The default stays a tenth of a second, heard about 78 ms late on
  average; 2048 frames at 44,100 Hz are 35 ms and 1024 are 23, with no silent
  frame in 6 seconds on Windows. A length under two passes of the device is
  raised to that. (#4301)
