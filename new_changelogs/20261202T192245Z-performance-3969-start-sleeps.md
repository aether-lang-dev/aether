- **`scheduler_start` sleeps while the cores start.** It spun on the count
  of cores ready, holding a CPU that a starting core could have run on. It
  now sleeps on that count with the call a parked core sleeps on, and the
  last core to be ready wakes it (#3969). On an idle i7-13700K the start
  took as long as before: all cores ready 0.16 ms after the call with 4
  CPUs and 0.49 ms with all of them, 16 cores (medians of 11 runs, inside
  the spinning start's ranges).
