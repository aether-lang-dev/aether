- **std.audio can read a source through a band-limited resampler.** A
  source at another rate than the engine's, a `pitch` and a Doppler shift
  all went through miniaudio's linear resampler with no low pass, whose
  response is sinc squared: a 15 kHz tone from a 44.1 kHz source played
  3.4 dB down, 2.9 dB under a pitch of 1.125, and a rising pitch folded the
  top back (20 kHz at a pitch of 1.5 left an 18 kHz image 4 dB down).
  `audio.set_resampler(audio.RESAMPLER_SINC)`, before `open`, installs a
  Kaiser-windowed sinc (Smith's bandlimited interpolation) in its place:
  flat within 0.1 dB to 15 kHz, and under a rising pitch its cutoff follows
  the output's Nyquist, so that image is 88 dB down. `RESAMPLER_LINEAR`
  stays the default; `audio.resampler()` reads back the one set (#4149).
