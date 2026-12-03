- **The benchmark results are published with their spread and their limits.**
  The README and `docs/performance-benchmarks.md` give the latest full run
  of the cross-language suite, every language and pattern with its range,
  CV, CPU per message and memory, grouped by tier, and say where Aether is
  behind (CPU per message in fork-join) or where the run does not settle
  the order. The performance page records why fork-join ran ninth and the
  measurements of each scheduler change that fixed it (#3931). It no longer
  lists Main Thread Actor Mode, removed in #3112, and it gives the inline
  payload as #3534 has it (a message struct of up to 28 bytes on 64-bit).
  The results page ranks each tier without medals, names the runtimes
  whose ranges overlap Aether's, calls the inverse of throughput ns/msg
  rather than latency, and its `file://` hint points at the suite's own
  server.
