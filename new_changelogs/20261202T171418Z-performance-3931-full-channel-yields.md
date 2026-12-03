- **The main thread waiting for room in a full channel yields the
  processor every 16 looks, not every 1000.** A channel fills when its
  core is not running, and where threads outnumber CPUs that core can be
  waiting for the main thread's own CPU: it got the CPU back about once per
  channel's worth of messages. A stream to one actor whose core shares the
  main thread's CPU (the suite's counting in its slow mode, which made its
  runs bimodal): 18.0M to 48.3M messages a second, against 61.5M with a CPU
  each. Fork-join on 4 CPUs: 27.8M to 32.3M a second, 8.9M to 9.8M per
  CPU-second (#3931).
