# std.deadline

A time limit a program puts on code of its own.

```aether,run
import std.deadline

forever() {
    int i = 0
    while i >= 0 { i = (i + 1) % 1000 }
}

main() {
    try {
        deadline.within_ms(50, || {
            defer println("cleaned up")
            forever()
        })
    } catch why {
        println("stopped: ${why}")
    }
    println("still here")
}
```
```output
cleaned up
stopped: the deadline passed
still here
```

| | |
|---|---|
| `within_ms(ms, work)` | runs `work` for at most `ms` milliseconds; waiting counts |
| `within_cpu_ms(ms, work)` | the same, counting the processor time this thread uses |
| `PASSED` | the reason `catch` receives: `"the deadline passed"` |

Past the limit, `work` ends at its next safe point. Its `defer`s run, what it
holds is released, and the call panics with `PASSED`. A panic of `work`'s own
goes on to the caller unchanged.

A `try` inside `work` does not catch the limit: its handler does not run, so
the code cannot swallow the limit and go on. Limits nest, 8 deep on a thread.
The outermost one that has passed ends the code, whatever the inner ones say.

`within_cpu_ms` never stops code that waits for ever. On wasm, where the
system does not tell a thread's own time, it counts as `within_ms` does.

## What a limit does not stop

The safe points are the head of each loop, the entry of a function that ends
by calling itself, and `json.parse` as it reads. Between two of them nothing
is stopped:

- recursion without a loop. Without end it runs out of stack first; build
  with `ae build --stack-check` to make that a panic too;
- one call into C, or into the system: a `read` that waits, a sort, a regex;
- other threads and actors. An actor sent to from inside `work` handles the
  message on its own time, even when its step runs on this thread. Put the
  limit inside the actor's handler to limit that.

A `defer` that runs because of the limit is not cut short by it.

On `wasm32-wasi` no panic can be caught, so a passed limit ends the program.

In a library built with `--emit=lib`, the host's own deadline
([emit-lib.md](../../docs/emit-lib.md)) comes first and is not the script's to
catch.

## What it costs

Importing the module puts a check at the head of every loop in the program,
the imported modules' too. With no limit in force it was too small to measure.
With one it was about 2 ns a turn on an x86-64 laptop: a loop that did almost
nothing took nearly four times as long, a prime sieve a little under three. A
program that does not import the module has no checks.
