- **std.audio has a master limiter.** `audio.set_limiter(ceiling_db,
  release_ms)` turns on a look-ahead peak limiter on the engine's final
  mix, after every source and group, on a device engine and a headless one
  alike; `audio.limiter_off()` turns it off, and it is off until called.
  No sample leaves above the ceiling however far the sources sum past full
  scale (three full-scale sources render at most 0.966 at -0.3 dBFS). The
  gain holds for 50 ms after a peak, so a steady tone down to 20 Hz is not
  pumped, then recovers over `release_ms`; a mix that stays under the
  ceiling comes out bit-identical. The look-ahead makes the output 5 ms late
  while it is on, `audio.limiter_latency_frames()` frames (#4020).
