- **The runtime docs give the scheduler's batch cap and both step bounds.**
  They said a pass takes up to 1024 messages; it takes at most 512. They
  now also say where a core's bound of 64 steps of one actor holds (after
  a delivery) and where it does not (while it delivers a run of that
  actor's messages, up to 512). The CPU print no longer claims SIMD or
  MWAIT effects no runtime path has, and `use_lockfree_mailbox` agrees with
  `aether_runtime_has_feature()`.
