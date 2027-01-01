- **Repeated audio updates let a tap finish fading out** (#4327).
  Writing the same targets every frame used to restart their 50 ms
  glides. A tap could keep sounding indefinitely and bend the pitch
  when reused at a new delay. Each tap control and filter now finishes
  its glide on time even as other settings change.
