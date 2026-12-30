- **`ae build --stack-check`**: running out of stack is a panic a `try`
  catches, with defers run and memory released. Opt-in; one comparison at the
  entry of each function that calls another.
- **`AETHER_CATCH_SIGNALS=1` covers a `try` outside an actor** for a read or
  write through a null pointer and an integer division fault. It acted only
  inside an actor's step, and a program without actors never installed it.
