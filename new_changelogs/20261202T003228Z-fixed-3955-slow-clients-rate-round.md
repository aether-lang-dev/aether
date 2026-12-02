- **The slow-clients rate round judges the server, not the client's
  sleeps.** Its client sent a chunk after each `sleep(250)`, so a runner
  that woke it late added the delay to every chunk after, and one freeze of
  a second left the server a gap it rightly answered 408, failing the round
  (macOS ARM64). The client now paces itself by the clock, a late wake-up
  made up at the next chunk, measures its own sends against the server's
  limits, and reports "client too slow, not judged" when it fell behind. A
  sweep of an injected freeze from 0 to 1500 ms (`SLOW_RATE_SWEEP=<seed>`)
  shows 200 for every schedule the limits accept and 408 for every one they
  do not; each run checks a 1 s freeze is answered 408 (#3955).
