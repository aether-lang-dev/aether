- **Producers on cores no longer share one counter for their deferred
  sends.** A send whose target core's queue was full waits in the sender's
  deferred sends, and every such send and every flush of them added to one
  global counter with a locked add, so in a fan-in from actors on several
  cores every producer core wrote the same cache line: about 10% of the
  producer's time in bench-core's `fanin_8_actors`. Each core's thread now
  counts its own on its own word, which the wait for quiescence sums; a
  thread that is no core's (main, a C thread) still counts on the shared
  one.
