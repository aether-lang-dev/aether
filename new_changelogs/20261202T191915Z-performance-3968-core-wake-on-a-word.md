- **Waking a parked core costs its sender less, and a burst wakes it once.**
  A parked core slept on a condition variable, so the sender that woke it
  took the core's lock, signalled and unlocked, and the woken core went back
  to sleep on the lock the sender still held. A core now sleeps on its
  `parked` word with the platform's own call (`futex` on Linux,
  `WaitOnAddress` on Windows, `__ulock_wait` on macOS, a condition variable
  elsewhere), and the first sender that finds it parked takes the word back
  to 0 and wakes it, so the rest of a burst wake no one (#3968). On 4 CPUs of
  an i7-13700K under Windows the sender's mean cost per wake fell from 7.7 us
  to 4.5 us (median of 11 runs of 200 wakes) and its 90th percentile from
  20.8 us to 9.1 us; a single uncontended wake stays about 2 us, the kernel's
  own.
