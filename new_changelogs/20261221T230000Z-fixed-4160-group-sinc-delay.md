- **A grouped source plays on time under `RESAMPLER_SINC`.** A group ran
  the engine's pitch resampler, though groups have no pitch. miniaudio feeds
  a group as many input frames as it makes output, and the sinc resampler
  reads its kernel's reach ahead. So the group pulled a second block from
  its sources and played them a render call late: a volume or fade set
  between two calls was heard one call later (#4160). Under linear, a
  grouped source played a frame late. Groups now run no resampler, and a
  grouped source plays sample for sample as a direct one.
