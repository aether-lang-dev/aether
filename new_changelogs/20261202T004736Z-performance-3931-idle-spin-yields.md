- **An idle core's spin yields the processor, so a fan-out is not held up
  where threads outnumber CPUs.** A program has a core per CPU and its main
  thread besides, and a core with nothing to do spun 2 ms before parking
  without giving up its CPU. A thread with work queued for that CPU (the
  main thread sending a fork-join's fan-out, or the core whose full queue
  it was waiting on) waited out the spin at every batch: with 4 cores on 4
  CPUs, as on the cross-language suite's runner, fork-join ran 1.0M
  messages a second (0.27M per CPU-second), and 200000 messages on one CPU
  took 3.8 s. Past its first 1024 passes the spin now yields every 64: 20.5M
  a second (4.9M per CPU-second) on 4 CPUs, and 20 ms for the 200000 on
  one. The other patterns and `make bench-core` are unchanged (#3931).
