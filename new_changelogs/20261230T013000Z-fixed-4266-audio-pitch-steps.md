- **`std.audio` plays the pitch it is given.** A pitch was taken to the
  thousandth below: at 0.1 a slow glide moved in steps of 1 %, a pitch under
  0.001 was not applied at all, and a 44.1 kHz source in a 48 kHz mix played
  0.08 % flat once its pitch had been set, to 1 included. It is now the
  nearest millionth, under both resamplers and with Doppler. (#4266)
