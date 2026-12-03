- **The runtime docs describe the scheduler as it runs.** They described a
  per-actor SPSC queue unused since #3292, a 32-slot mailbox (16 since
  #3776), a time-based drain limit behind `AETHER_PREEMPT` that #3090
  removed, lock-free mailbox, SIMD and MWAIT flags that nothing reads,
  profiler timings nothing records, and P-core-only scheduling on Apple
  Silicon, where every CPU is used. The docs, the header comments and
  `runtime_config_example.c` now say what the code does, and the verbose
  configuration print calls its flags recorded rather than active.
