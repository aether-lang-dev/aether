- **`std.audio`'s vendored stb_vorbis is upstream v1.25, byte for byte.** It
  was v1.22, which formed a seek pointer before checking it against the
  stream's length (CodeQL `cpp/pointer-overflow-check`); v1.25 checks the
  offset first, along with upstream's other fixes since 1.22.
