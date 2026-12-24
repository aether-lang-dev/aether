- **`worker.shares(n, part)`: one loop shared among threads.** Runs
  `part(i)` for every `i` in `0..n-1` on the pool and the calling thread,
  and returns once all have finished. It delivers nothing, so it joins with
  a main-thread poster installed, where `wait()` refuses: a UI program no
  longer counts its own shares. Called from inside a worker job it doesn't
  wait on itself, as the calling thread takes shares too.
