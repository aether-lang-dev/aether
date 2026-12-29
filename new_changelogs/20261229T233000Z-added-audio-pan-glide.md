- **`audio.pan_ms(src, p, ms)` glides a source's pan.** `pan` sets it in one
  sample, so a source that changed side while it sounded stepped down in one
  ear and up in the other, and ticked. `pan_ms` turns the angle a sample at a
  time over `ms`, at equal power all along, for mono and stereo sources, with
  or without filters and taps. `pan` just before it says where it starts. A
  source whose pan does not move mixes to the bit as before. `pan` now
  refuses a value that is not a number. (#4288)
