- **What the benchmark job's sbt cache covers, stated.** setup-java saves
  sbt's downloads only after a run that passes, so a run that finds the
  cache makes no request to Maven Central for them; a cold run (a new sbt
  version, or a cache GitHub evicted after 7 days unread) still downloads
  them and can still meet Central's HTTP 429. With CPU per message omitted
  for a run of 1,000 messages or fewer, where a timed run is all start-up,
  the runner no longer reports a figure that measures nothing.
