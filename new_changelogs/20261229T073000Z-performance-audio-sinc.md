- **`RESAMPLER_SINC` costs a half to a ninth of what it did.** One mono source in
  the mix takes 9 ns a frame at a pitch of 1 (81 before), 22 below it (87), 40
  just above it (88) and 154 at 8 (658). What it plays differs from before by
  less than -130 dB, and by nothing at a pitch of exactly 1 (#4265).
