- **`fanout_one_cpu` runs with nothing beside it (#4014).** It pins its
  threads to one CPU and holds their wall time there to 3 times the same
  stream on the process's CPUs. The sweep ran it beside `nproc` other tests,
  and whichever landed on that CPU took time the test read as its own
  threads holding it. It now has the `RUN_ALONE` marker the timing-asserting
  tests use (#3604); the bound is unchanged.
