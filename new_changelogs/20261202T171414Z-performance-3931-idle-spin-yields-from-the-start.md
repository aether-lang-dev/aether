- **An idle core's spin yields the processor from its first passes, so a
  fan-out on as many cores as CPUs gets the CPU it waits for.** The spin
  yielded only past its first 1024 passes (about 60 us), and the gaps a
  fan-out leaves are shorter: a fork-join's cores are idle 10 to 20 us
  between the main thread's batches, so with 4 cores on 4 CPUs they never
  yielded, and the main thread, which shares a CPU with one of them, spent
  42 of its 53 ms of sending waiting on full channels whose cores could not
  run. The spin now yields every 16 passes from the first. Fork-join on 4
  CPUs: 16.4M to 27.8M messages a second, 5.2M to 8.9M per CPU-second. A
  stream to one actor whose core shares the main thread's CPU (the suite's
  counting, in its slow mode): 8.3M to 18.0M a second. Ping-pong, the
  thread ring and skynet are unchanged within noise (#3931).
