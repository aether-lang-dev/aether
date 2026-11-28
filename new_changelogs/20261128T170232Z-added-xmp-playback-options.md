- **contrib.xmp: interpolation and stereo separation.** Every player had
  libxmp's defaults (linear interpolation, full stereo separation) with no
  way to change them. `xmp.set_interpolation(p, mode)` takes
  `xmp.INTERP_NEAREST`, `xmp.INTERP_LINEAR` or `xmp.INTERP_SPLINE`, and
  `xmp.set_stereo(p, percent)` takes a separation from 0 (mono) to 100;
  `xmp.interpolation(p)` and `xmp.stereo(p)` read them back. libxmp accepts
  both only while a player is playing and resets them at every start, so
  the player keeps them and applies them again after each `start` (and so
  `sound` and `stream_open`); they may be set before `start` and survive
  seeking.
