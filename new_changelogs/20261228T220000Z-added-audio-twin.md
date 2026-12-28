- **`audio.twin(src)` plays a source a second time, from the same sample
  on.** It is a source of its own, with its own volume, fade, pan, pitch,
  filter, taps and group, so one engine note can be heard from two cameras
  during a cut. It works for loaded sources, streams and generators, which
  share their bytes, queue or generated frames (#4220).
