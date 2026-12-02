- **The benchmark suite's CPU per message covers the messages.** Each run's
  CPU time was read from `/usr/bin/time` in hundredths of a second, and the
  messages per CPU-second divided by the whole process's CPU, so a JVM's or a
  BEAM's start was counted into every message and a fast pattern's figure was
  off by up to a factor of 2 from rounding. The runner now reads the CPU time
  in milliseconds from bash's `time` and subtracts what a run of 1,000
  messages costs (the median of three). The results record that start-up cost
  as `startup_cpu_seconds`, and each machine's hardware threads per core
  (#3965).
