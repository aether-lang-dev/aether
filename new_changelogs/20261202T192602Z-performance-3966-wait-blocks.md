- **`wait_for_idle()` sleeps while the actors work.** It polled the message
  counters with a yield between counts, and a yield with nothing else to run
  returns at once, so the waiting thread held a whole CPU for as long as the
  actors worked: 984 ms of CPU in a 1 s wait. It now sleeps on a word, and a
  thread that handled messages wakes it once it runs out of work (a core
  after a few idle passes, an actor's own thread as it goes idle); woken, it
  confirms quiet exactly as before (#3966). The same wait now uses 0 ms. On
  the benchmark suite's ping-pong and thread ring, 1M messages on 4 CPUs of
  an i7-13700K, messages per CPU-second rose from 10.9 to 21.3 M and from
  14.8 to 26.4 M at the same throughput, and a thread ring no longer slows
  by a fifth when the waiting thread lands on the other hardware thread of
  the ring's core. 2,000 short waits in a row take 61 ms instead of 88.
