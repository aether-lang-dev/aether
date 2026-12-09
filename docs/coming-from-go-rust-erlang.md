# Coming from Go, Rust or Erlang

Aether borrows from all three: Go's `(value, err)` returns and single tool,
Erlang's actors and `!`, and, like Rust, deterministic memory without a
garbage collector, here by counting rather than by borrowing. This page
says what carries over from each, and what does not, so your habits help
rather than mislead. [The tutorial](tutorial.md) teaches the language; the
[glossary](glossary.md) defines its words.

## From Go

| In Go | In Aether |
|---|---|
| `go f()` and channels | Actors: `spawn(Worker())`, `w ! Job { ... }` to send, `w ? Ask { ... }` to wait for a reply. There is no `go` keyword and there are no channels |
| `v, err := f()`, `if err != nil` | `v, err = f()`, `if err != ""`. An error is a string, empty for success. `T!` and `expr!` are the short forms |
| The garbage collector | None. Strings, closures and the values built from them are counted by the compiler and freed when the last reference goes; handles (a list, a map, a socket) are freed by the program, usually with `defer` |
| `defer` runs when the function returns | `defer` runs when its **scope** ends, so a `defer` in a loop body runs every iteration |
| Interfaces and methods | No interfaces and no method dispatch. Structs are data and behaviour is functions: `x.f(a)` is only another way to write `f(x, a)`, and a closure or a function value is the way to pass behaviour |
| Generics | None. The std containers hold any value and read it back through a typed getter (`list.get_string(l, i)`) |
| `go test`, `gofmt`, modules | `ae test` with `std.spec`, `ae fmt`, `ae add` (hash-pinned, from any forge) |
| `os/exec` | `os.run_capture(program, args, env)`: an argument list and no shell |

What feels the same: one tool for building, running, testing and
formatting; errors as values checked at each call; a standard library
with an HTTP server and client.

## From Rust

| In Rust | In Aether |
|---|---|
| Ownership, borrowing, lifetimes | No borrow checker. The compiler counts references to strings, closures and what holds them, under four rules ([the ownership model](design/ownership-model.md)), and frees at a point the source shows. `@scoped` makes "this does not escape its block" a checked promise when you want one |
| `Result<T, E>` and `?` | `(value, err)` returns, `T!` and `expr!` to pass an error up |
| `Option<T>` | `T?`, with `none`, `v!` to unwrap, `v ?? d` for a default and `v?.field` to chain |
| `enum` with data, `match` | Sum types and `match`, checked for every case at compile time |
| Traits and generics | Neither (see Go, above) |
| `unsafe` and FFI | `extern` declares a C function and calls it directly; `@source("x.c")` compiles your own C in. Aether emits C, so there is no binding layer |
| `Send`, `Sync`, `Arc<Mutex<T>>` | State that changes lives in an actor, which handles one message at a time; messages carry copies or counted references |
| `cargo` | `ae` (build, run, test, fmt, packages, versions) |

What feels the same: no garbage collector and no pauses; errors and
absence in the type; one tool. What does not: there is less to prove to
the compiler. Rust's types prove that memory is used safely; Aether counts
references as the program runs, by rules the compiler applies for you, and
Aether's own test suite checks that counting under the sanitizers.

## From Erlang and Elixir

| In Erlang or Elixir | In Aether |
|---|---|
| Processes | Actors: `actor Name { state ...; receive { ... } }`, started with `spawn` |
| `Pid ! Msg` | `ref ! Msg { field: value }`. Each message type is declared (`message Msg { field: T }`), so a misspelled message name or field is a compile error |
| `receive` on tuples | `receive` arms match on the message type and bind its fields: `Msg(field) -> { ... }` |
| `gen_server:call` | `ref ? Msg { ... }`, answered by `reply` in the handler |
| Supervisors | `std.supervise`: `one_for_one` and the other strategies, restart limits, `transient` children |
| `[H \| T]` | `*StringSeq` matches `[h \| t]` the same way ([sequences](sequences.md)) |
| The BEAM's preemptive scheduler | Native threads with work stealing, and no preemption: a handler runs to completion on its scheduler thread, and the actors that share that thread wait for it. Blocking or long work goes to [`std.worker`](../std/worker/README.md), a thread pool outside the scheduler ([actor concurrency](actor-concurrency.md)) |
| Immutable data | Locals and actor `state` can change; an actor's state is private to it, so nothing else sees the change |
| Distribution, hot code loading | Neither: actors live in one process. A service talks to another over HTTP or TCP |

What feels the same: actors, `!`, `receive`, letting a supervisor restart
what crashed. What does not: it compiles to a native binary with no VM,
and messages are typed.

## Where next

[The tutorial](tutorial.md) chapter 2 for actors, [Build a
service](build-a-service.md) for a whole program, and [the language
reference](language-reference.md) for the details.
