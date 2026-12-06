- **A struct a closure captures is published, as a captured slice is.** A
  closure may run on another thread (`std.worker`'s pool), so what its
  environment holds is published and its counts taken atomically. A captured
  slice was; a captured struct was only copied, so threads running the
  closure took and gave back its slices with plain counts, and a count could
  be lost (TSan: seven races in a twelve-worker program, none now). The
  environment's copy of a struct, and of a tuple, optional or array it
  captures, now publishes what it holds.
