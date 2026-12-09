- **std.worker keeps a detached thread's node referenced at exit.** The exit
  handler detaches each `run_detached` thread still inside its job, then
  cleared its list, so a thread that went on to finish left its node and
  job referenced by nothing, and macOS `leaks` (and LeakSanitizer) reported
  them as a root leak from `own_spawn`. The nodes now move to a second
  list, as do the parent's nodes in a forked child, so they stay
  referenced; `aether_worker_detached_threads()` reports how many. (#3989)
