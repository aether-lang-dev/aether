- **`aetherc --time-phases` counts CPU time finely on Windows, and the two
  tests that compare it no longer fail there for a linear compiler.** Windows'
  process times move a clock tick, about 15.6 ms, at a time, so a short phase
  read as one or two ticks; the cycles the process ran are used instead, where
  their rate can be measured. `lookup_index_scaling` and `name_index_scaling` read 3.0 to 3.4
  against a bound of 3 on GitHub's Windows runners, which stopped the 0.1056.0
  and 0.1057.0 releases. They now compare 2000 with 16000 declarations against
  a bound of 4.5 (idle, 1.2 to 1.4; with the walks they guard against put
  back, 5.9 to 15.6), and the sweep prints what a test that runs alone
  measured when it passes too.
