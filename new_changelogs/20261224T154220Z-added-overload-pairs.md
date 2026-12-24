- **The HTTP benchmark reports every round where a change lost ground.**
  It repeats the writes without the arithmetic loop, compares both
  scheduler builds on five actor workloads and lets a manual run choose
  the initial HTTP worker count. The report checks the recorded requests
  against the workload and summary before comparing rounds.
