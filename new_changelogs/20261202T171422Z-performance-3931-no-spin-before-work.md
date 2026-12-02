- **A core that has had no work does not spin.** Every core of a program
  spun for 2 ms as the program started, whether an actor ever ran on it:
  with 16 cores, 27 to 30 ms of the 75 ms of CPU a 1M-message stream to one
  actor took. A core now parks until it is first given work, and spins only
  after work, for the message that comes a moment after the last. Counting
  on 16 cores: 15.5M to 27.4M messages per CPU-second at the same rate;
  skynet's CPU 22 ms to 8 ms; ping-pong 7.5M to 9.5M per CPU-second
  (#3931).
