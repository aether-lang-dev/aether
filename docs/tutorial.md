# Learn Aether: the tutorial

This tutorial is the story told alongside [the path through the
examples](../examples/README.md). The path is the code: one file per idea,
each saying how to run it and ending with what it prints. This page says
what each step shows and why it comes where it does. Every chapter puts
programs on the page that CI runs, lists the mistakes newcomers make there,
and ends with exercises and their answers. A [quick reference](#quick-reference)
of the syntax closes the page.

Read a chapter, then run its examples in order from the repository root
and change them:

```bash
ae run examples/01-language/01-hello.ae
```

Every program on this page is compiled by CI, and the ones followed by
their output are run and compared, so what you read is what Aether does
today. [Getting started](getting-started.md) installs the toolchain; the
[glossary](glossary.md) defines the words this page uses; the [language
reference](language-reference.md) has everything else.

1. [The language](#1-the-language)
2. [Actors](#2-actors)
3. [The standard library](#3-the-standard-library)
4. [C and other languages](#4-c-and-other-languages)
5. [Containing code](#5-containing-code)
6. [Tools](#6-tools)
7. [Programs](#7-programs)

---

## 1. The language

Aether compiles to C: `ae run` turns a file into a native program and runs
it. A program is a set of functions, and it starts at `main()`. There are
no classes and no methods: structs are plain data, behaviour is functions,
and the one stateful thing with an inside and an outside is the actor
(chapter 2).

### Values, strings and control flow

[01-hello](../examples/01-language/01-hello.ae),
[02-values-and-types](../examples/01-language/02-values-and-types.ae),
[03-strings](../examples/01-language/03-strings.ae),
[04-control-flow](../examples/01-language/04-control-flow.ae)

A line ends a statement, and `${...}` puts any value into a string. A local
takes its type from the first value it is given and keeps it; to name the
type, write it before the name (`int n = 0`) or after it with `let`
(`let xs: int[3] = [1, 2, 3]`). Conditions need no parentheses, every body
takes braces, and `if` is also a value:

```aether,run
main() {
    temps = [12, 19, 25, 31]
    for i in 0..temps.len {
        t = temps[i]
        feel = if t < 15 { "cold" } else if t < 28 { "mild" } else { "hot" }
        println("${t} C is ${feel}")
    }
}
```

```output
12 C is cold
19 C is mild
25 C is mild
31 C is hot
```

A string is immutable text that knows its length; `==` compares contents.
What takes strings apart and builds new ones is in `std.string`, called
through the module's name: `string.length(s)`, `string.to_upper(s)`.

### Functions

[05-functions](../examples/01-language/05-functions.ae)

Parameters can have defaults and calls can name their arguments. A
function can return several values, which the caller takes apart, and a
function can be written as clauses, each for one shape of argument:

```aether,run
min_max(xs: int[]) -> (int, int) {
    lo = xs[0]
    hi = xs[0]
    for i in 1..xs.len {
        if xs[i] < lo { lo = xs[i] }
        if xs[i] > hi { hi = xs[i] }
    }
    return lo, hi
}

describe(0) -> "zero"
describe(n) when n < 0 -> "negative"
describe(n) -> "positive"

greet(name: string, greeting: string = "Hello") -> string {
    return "${greeting}, ${name}"
}

main() {
    lo, hi = min_max([7, -2, 9, 4])
    println("${lo} .. ${hi}")
    println("${describe(0)} ${describe(-5)} ${describe(3)}")
    println(greet("Ada"))
    println(greet(greeting: "Welcome", name: "Grace"))
}
```

```output
-2 .. 9
zero negative positive
Hello, Ada
Welcome, Grace
```

### Data: structs, enums, sum types and match

[06-structs](../examples/01-language/06-structs.ae),
[07-enums-and-sums](../examples/01-language/07-enums-and-sums.ae),
[08-match](../examples/01-language/08-match.ae)

A struct is a record held by value: assigning or passing one copies it,
and a function that should change the caller's takes its address, `&p`.
An enum is a set of named constants. A sum type is a value that is exactly
one of several structs, and `match` over it must cover every one, so
adding a variant shows every place that has to learn it:

```aether,run
struct Deposit { amount: int }
struct Withdraw { amount: int }
struct Close {}

type Command = Deposit | Withdraw | Close

apply(balance: int, c: Command) -> int {
    return match c {
        Deposit -> balance + c.amount
        Withdraw -> balance - c.amount
        Close -> 0
    }
}

main() {
    let cmds: Command[3] = [Deposit { amount: 50 }, Withdraw { amount: 20 }, Deposit { amount: 5 }]
    balance = 0
    for i in 0..cmds.len {
        balance = apply(balance, cmds[i])
    }
    println("balance: ${balance}")
}
```

```output
balance: 35
```

Inside an arm, the value is that variant, so `c.amount` reads its field.
`match` also takes literals, ranges, strings, list patterns such as
`[head | tail]` and struct patterns; it is an expression, so it has a value.

### Absence and failure

[09-optionals](../examples/01-language/09-optionals.ae),
[10-errors](../examples/01-language/10-errors.ae)

Two different things, two different tools. A value that may be absent is
an optional, `T?`: `none` or a value, read with `??` for a fallback. An
operation that can fail returns its value and an error string, `""` when
it worked; `-> T!` names that pair, and `or` gives a fallback:

```aether,run
import std.string

first_even(xs: int[]) -> int? {
    for i in 0..xs.len {
        if xs[i] % 2 == 0 {
            return xs[i]
        }
    }
    return none
}

parse_percent(text: string) -> int! {
    n, err = string.to_int(text)
    if err != "" {
        return 0, "'${text}' is not a number"
    }
    if n < 0 || n > 100 {
        return 0, "${n} is not a percentage"
    }
    return n
}

main() {
    println(first_even([3, 8, 5]) ?? -1)
    println(first_even([3, 5]) ?? -1)

    v, err = parse_percent("120")
    println("${v} [${err}]")
    println(parse_percent("42") or 0)
    println(parse_percent("lots") or 0)
}
```

```output
8
-1
0 [120 is not a percentage]
42
0
```

`match` takes an optional apart: `none -> ...` for the empty case and
`some(n) -> ...` binds the value. A panic is neither: it is for a bug. It unwinds to the nearest `try`, and
outside one it ends the program. A bad index, a broken contract and a
`none` forced open with `!` are panics.

### Arrays, slices and collections

[11-arrays-and-slices](../examples/01-language/11-arrays-and-slices.ae),
[12-collections](../examples/01-language/12-collections.ae)

`[1, 2, 3]` is a fixed array, a value like a struct. A slice, `int[]`, is
a view of elements stored elsewhere, so a parameter typed `int[]` takes any
array without copying it. Every index is checked. For things that grow,
`std.list`, `std.map` and `std.set` give handles (below).

### Functions as values, and modules

[13-closures](../examples/01-language/13-closures.ae),
[14-modules](../examples/01-language/14-modules/main.ae)

`|x| -> x * 2` is a function value, and a closure sees the variables
around it. A call followed by a block, on the same line, takes the block
too. A bare block, `f() { ... }`, runs at once inside the call: std's
builders fill a list this way (`sandbox.new("w") { grant_fs_read(p) }`).
`f() callback { ... }` hands the block over as a closure that `f` runs
when it chooses (`sandbox.enforce(grants) callback { ... }` runs it under
the grants, and `spec.it(name) callback { ... }` when the test runs).
A module is a directory under `lib/` with a `module.ae` whose
`exports(...)` line names what other files may use.

### Contracts, defer and ownership

[15-contracts](../examples/01-language/15-contracts.ae),
[16-defer](../examples/01-language/16-defer.ae),
[17-ownership](../examples/01-language/17-ownership.ae)

`requires` and `ensures` state what a function needs and what it
promises, and a broken one is a panic naming the clause. `defer` runs its
statement however the block ends.

Ownership is the last step of the chapter because it explains the others.
Aether has no garbage collector, and it does not ask you to free
everything either. Three rules cover it:

- **Counted values**: strings, closures, string sequences, and the
  structs, tuples, optionals, sum values and fixed-size arrays made from
  them. The compiler counts them and frees them; you write no free.
- **A slice's buffer** (`make([]T, n)`, or one `push` grows) has one owner.
  A local that holds it releases it when its scope ends, as does a local,
  a caller or a `@keep` parameter it moves to. Put in a struct's field, a
  module `var`, a tuple or a message, or held by a local a closure
  captures, it is yours to give back with `free` (`free(s.items)` empties
  the field).
- **A handle**, a `ptr` a module gave you (a list, a map, a JSON document,
  a socket), is the program's to free, through its module, and `defer`
  keeps the free next to the `new`:

```aether,run
import std.list

main() {
    names = list.new()
    defer list.free(names)
    list.add(names, "ada")
    list.add(names, "grace")
    println("${list.size(names)} names")
}
```

```output
2 names
```

### Common mistakes

- **Freeing what the compiler frees, or not freeing what it leaves.** A
  string needs no free, nor does a `make` buffer a local holds; freeing a
  parameter the function only borrows is refused (E0901). A buffer stored
  in a struct's field is not freed with the struct: free it.
- **Forgetting a handle.** A `list.new()` with no `list.free` leaks it.
  Write the `defer` on the next line.
- **Changing a local's type.** `count = 0` then `count = "many"` is a
  compile error, not a new variable.
- **A panic for an expected failure.** Bad input from a user is an error
  to return (`T!`), not a panic; panics are for bugs.
- **Reading an element of a list or map as a string without its getter.**
  Elements come back untyped; `list.get_string` and `map.get_string` say
  when one is not a string.

### Exercises

**1. FizzBuzz.** Print 1 to 15, but "Fizz" for multiples of 3, "Buzz" for
multiples of 5, and "FizzBuzz" for both.

<details>
<summary>An answer</summary>

```aether,run
fizzbuzz(n: int) -> string {
    if n % 15 == 0 { return "FizzBuzz" }
    if n % 3 == 0 { return "Fizz" }
    if n % 5 == 0 { return "Buzz" }
    return "${n}"
}

main() {
    line = ""
    for i in 1..16 {
        line = "${line}${fizzbuzz(i)} "
    }
    println(line)
}
```

```output
1 2 Fizz 4 Buzz Fizz 7 8 Fizz Buzz 11 Fizz 13 14 FizzBuzz 
```

</details>

**2. The largest.** Write `largest(xs: int[]) -> int?`, `none` for an empty
slice, and print the largest of `[4, 11, 7]` and of `[]`, with "nothing"
for the second.

<details>
<summary>An answer</summary>

```aether,run
largest(xs: int[]) -> int? {
    if xs.len == 0 {
        return none
    }
    best = xs[0]
    for i in 1..xs.len {
        if xs[i] > best { best = xs[i] }
    }
    return best
}

show(v: int?) -> string {
    return match v {
        none -> "nothing"
        some(n) -> "${n}"
    }
}

main() {
    println(show(largest([4, 11, 7])))
    println(show(largest([])))
}
```

```output
11
nothing
```

</details>

**3. A result that can fail.** Write `divide(a: int, b: int) -> int!` that
fails with "division by zero", and print `divide(9, 3)` and, with `or` and
a fallback of -1, `divide(1, 0)`.

<details>
<summary>An answer</summary>

```aether,run
divide(a: int, b: int) -> int! {
    if b == 0 {
        return 0, "division by zero"
    }
    return a / b
}

main() {
    q, err = divide(9, 3)
    println("${q} [${err}]")
    println(divide(1, 0) or -1)
}
```

```output
3 []
-1
```

</details>

---

## 2. Actors

Aether's concurrency is actors: a piece of state that messages reach.
Other code sends an actor a message, and the actor changes its own state,
one message at a time, so there are no locks to take. The scheduler runs
actors on every core, so many actors use the whole machine.

### A first actor, its state, and asking it

[01-first-actor](../examples/02-actors/01-first-actor.ae),
[02-state](../examples/02-actors/02-state.ae),
[03-ask-reply](../examples/02-actors/03-ask-reply.ae)

`message` declares what can be sent, `actor` what an actor does with each
kind, `spawn` starts one, `!` sends without waiting, and `?` sends and
waits for the handler's `reply`:

```aether,run
message Add { n: int }
message Total {}

actor Counter {
    state total = 0
    receive {
        Add(n) -> { total = total + n }
        Total() -> { reply total }
    }
}

main() {
    c = spawn(Counter())
    c ! Add { n: 5 }
    c ! Add { n: 7 }
    int t = c ? Total {}
    println("total: ${t}")
}
```

```output
total: 12
```

The ask sees both adds: messages from one sender reach an actor in the
order they were sent. `wait_for_idle()` is the other way to wait: it
returns once every actor has nothing left to do, receive timeouts that are
counting down included, so main can go on knowing what they did. (The end
of `main` waits for the messages already sent anyway.)

A handler can also reply with a message, `reply Found { value: v }`, and
the asker then gets that message's first field. A handler that returns
without replying, or has not replied after 5 seconds, gives the asker the
type's zero; `t, err = c ? Total {}` says which happened.

### Actors that talk to each other

[04-actor-refs](../examples/02-actors/04-actor-refs.ae),
[05-messages](../examples/02-actors/05-messages.ae),
[06-pipeline](../examples/02-actors/06-pipeline.ae),
[07-worker-pool](../examples/02-actors/07-worker-pool.ae)

What `spawn` returns is an `actor_ref`, a value that goes into messages and
state, so an actor can be told whom to answer; `self` is an actor's own.
A message owns the strings and arrays in it, so the sender can reuse its
variables at once; a `ptr` in a message hands the handle over. With refs
come the shapes of concurrent programs: a pipeline of stages, and a pool
of workers whose results a collector gathers. Order holds between one
sender and one receiver, never between two senders.

An arm binds each field to a local of the field's name, `Num(n)`; when
that name is taken, by a `state next` for instance, `Connect(next: n)`
binds the field `next` to `n` instead. An arm for a message with no
fields is `Total() ->` or `Total ->`, the same thing.

### Shapes of an actor's life

[08-state-machine](../examples/02-actors/08-state-machine.ae),
[09-timeouts](../examples/02-actors/09-timeouts.ae)

An enum as an actor's state, with a transition table, makes a state
machine that applies one event at a time. `receive { ... } after N -> { ... }`
does something when no message has come for N milliseconds: a watchdog.

### When actors fail

[10-crash-isolation](../examples/02-actors/10-crash-isolation.ae),
[11-ending](../examples/02-actors/11-ending.ae),
[12-links](../examples/02-actors/12-links.ae),
[13-supervisor](../examples/02-actors/13-supervisor.ae)

A panic in a handler ends that actor and nothing else. An actor also ends
when it stops itself (`actors.stop()`) or something kills it
(`actors.kill(ref)`), and whoever monitors it gets a `Down` with the
reason. A link ties two actors so that one's failure ends the other,
unless that one traps exits and takes the `Down` instead. A supervisor is
built from those: it links its children, and when one fails it restarts
it in place, so every ref to the child reaches the new one.

### Holding a producer back

[14-bounded-mailbox](../examples/02-actors/14-bounded-mailbox.ae),
[15-streams](../examples/02-actors/15-streams.ae),
[16-sharded-map](../examples/02-actors/16-sharded-map.ae)

A send never blocks, so an actor that receives faster than it handles
grows its mailbox without bound. `@mailbox(bound: N)` caps it: past N, a
send is refused at once, and `try_send` says so. `std.stream` bounds a flow
between two actors with credits, so a fast producer never has more than a
window of chunks in flight. And when one actor's mailbox is the
bottleneck, its work can be split over several by key.

### Common mistakes

- **Reading an actor's state while it runs.** A reference reaches an
  actor's state (`c.total`), but read while the actor is handling messages
  it races them. Ask it (`?`), or read after `wait_for_idle()`.
- **Expecting order between two senders.** Main and another actor sending
  to the same actor interleave in any order. Wait for one before the
  other, or route both through one sender.
- **Calling `wait_for_idle()` inside an actor.** It waits for every actor,
  this one too, so it can never return there; it panics instead. Call it
  from main.
- **Blocking in a handler.** A handler that sleeps, waits on a socket or
  computes for long stalls every actor that shares its core. Keep handlers
  short, and hand blocking work to [std.worker](../std/worker/README.md),
  a thread pool outside the scheduler.
- **Using a handle after sending it.** A `ptr` sent in a message belongs to
  the receiver now; the sender must not touch it again.

### Exercises

**1. A bank account.** An actor with a balance takes `Deposit { n }` and
`Withdraw { n }`, refusing a withdrawal larger than the balance, and
answers `Balance {}`. Deposit 100, withdraw 30, then try to withdraw 500,
and print the balance.

<details>
<summary>An answer</summary>

```aether,run
message Deposit { n: int }
message Withdraw { n: int }
message Balance {}

actor Account {
    state balance = 0
    receive {
        Deposit(n) -> { balance = balance + n }
        Withdraw(n) -> {
            if n > balance {
                println("refused: ${n} is more than ${balance}")
            } else {
                balance = balance - n
            }
        }
        Balance() -> { reply balance }
    }
}

main() {
    a = spawn(Account())
    a ! Deposit { n: 100 }
    a ! Withdraw { n: 30 }
    a ! Withdraw { n: 500 }
    int b = a ? Balance {}
    println("balance: ${b}")
}
```

```output
refused: 500 is more than 70
balance: 70
```

</details>

**2. A two-stage pipeline.** A `Doubler` doubles each number it gets and
sends the result on to a `Printer`, which prints it. Send 1, 2 and 3
through.

<details>
<summary>An answer</summary>

```aether,run
message Num { n: int }
message Connect { next: actor_ref }

actor Printer {
    receive {
        Num(n) -> { println("got ${n}") }
    }
}

actor Doubler {
    state next: actor_ref = null
    receive {
        Connect(next: n) -> { next = n }
        Num(n) -> { next ! Num { n: n * 2 } }
    }
}

main() {
    printer = spawn(Printer())
    doubler = spawn(Doubler())
    doubler ! Connect { next: printer }
    for i in 1..4 {
        doubler ! Num { n: i }
    }
    wait_for_idle()
}
```

```output
got 2
got 4
got 6
```

</details>

---

## 3. The standard library

[01-files](../examples/03-std/01-files.ae) ·
[02-json](../examples/03-std/02-json.ae) ·
[03-processes](../examples/03-std/03-processes.ae) ·
[04-http](../examples/03-std/04-http.ae) ·
[05-http-server](../examples/03-std/05-http-server.ae) ·
[06-http2-tls](../examples/03-std/06-http2-tls.ae) ·
[07-reverse-proxy](../examples/03-std/07-reverse-proxy.ae) ·
[08-proxy-pool](../examples/03-std/08-proxy-pool.ae) ·
[09-logging](../examples/03-std/09-logging.ae) ·
[10-tcp](../examples/03-std/10-tcp.ae) ·
[11-cryptography](../examples/03-std/11-cryptography.ae)

The standard library follows two rules from chapter 1 everywhere. A call
that can fail returns its value and an error string, so a program checks
`err` and goes on. What a module hands out as a `ptr` (a JSON document, a
server, a socket) is a handle the program frees through that module.

- **Files and processes.** `std.fs` reads, writes and walks the file
  system. `std.os` runs a program from an argument list, with no shell in
  between, and reads what it prints and its status.
- **Data.** `std.json` parses into a tree the program frees once, and
  builds documents to encode.
- **The network.** `std.http` serves by route and fetches: the same server
  API carries middleware, health probes and metrics, HTTP/2 and TLS, and
  `std.http.proxy` forwards to upstreams. `std.tcp` is the socket itself,
  the layer HTTP runs on: a byte stream, so a protocol says where a message
  ends.
- **Logs and secrets.** `std.log` writes levelled lines. The
  `std.cryptography` modules are written in Aether: hashes, HMACs,
  signatures, and the pure-Aether TLS.

The [standard library reference](stdlib-reference.md) lists every module
and call.

### Files

A call that touches the file system returns its result and an error
string, empty on success. `defer` puts the clean-up next to what it
cleans, and `exit(1)` ends the program with that status:

```aether,run
import std.fs
import std.string

main() {
    dir, err = fs.make_temp_dir("", "tour-")
    if err != "" {
        println("no temp dir: ${err}")
        exit(1)
    }
    defer fs.remove_tree(dir)

    path = fs.join_clean(dir, "todo.txt")
    werr = fs.write(path, "buy milk\ncall the bank\n")
    if werr != "" {
        println("write failed: ${werr}")
        exit(1)
    }
    text, rerr = fs.read(path)
    lines = string.lines(string.trim(text))
    println("${string.seq_length(lines)} lines, the first is \"${string.seq_head(lines)}\", read error [${rerr}]")

    _, missing = fs.read(fs.join_clean(dir, "nope.txt"))
    println("reading a missing file is an error: ${missing != ""}")
}
```

```output
2 lines, the first is "buy milk", read error []
reading a missing file is an error: true
```

`string.lines` gives the lines as a sequence: `seq_length` counts it and
`seq_head` is its first element ([sequences](sequences.md) has the rest).

### JSON

`json.parse` gives a tree the program frees once, with `json.free` on the
root. A value built with `json.str` or `json.from_int` belongs to the
object it is set into, so only the root is freed. The text below is a
heredoc: `<<JSON` starts a string that runs, as written, up to a line
holding only `JSON`, so the quotes inside need no escaping and `${...}` is
not read:

```aether,run
import std.json

main() {
    text = <<JSON
{"service": "api", "port": 8080, "owners": ["ada", "grace"]}
JSON
    doc, err = json.parse(text)
    if err != "" {
        println("bad config: ${err}")
        exit(1)
    }
    defer json.free(doc)

    port, _ = json.object_get(doc, "port")
    owners, _ = json.object_get(doc, "owners")
    first, _ = json.array_get(owners, 0)
    name, _ = json.get_string(first)
    println("port ${json.get_int(port)}, ${json.array_size(owners)} owners, the first is ${name}")

    answer = json.obj()
    defer json.free(answer)
    json.set(answer, "status", json.str("ok"))
    json.set(answer, "port", json.from_int(json.get_int(port)))
    out, _ = json.encode(answer)
    println(out)
}
```

```output
port 8080, 2 owners, the first is ada
{"status":"ok","port":8080}
```

### Serving and fetching HTTP

A server routes a path to a handler, a function that takes the request
and fills the response. `server_start_background` serves on its own
threads, so the same program can call itself; port 0 asks the system for
a free one:

```aether,run
import std.http

hello(req: ptr, res: ptr, ud: ptr) {
    name = http.get_query_param(req, "name")
    if name == "" {
        name = "stranger"
    }
    http.response_set_status(res, 200)
    http.response_set_header(res, "Content-Type", "text/plain")
    http.response_set_body(res, "hello, ${name}")
}

main() {
    server = http.server_create(0)
    defer http.server_free(server)
    err = http.server_bind(server, "127.0.0.1", 0)
    if err != "" {
        println("cannot listen: ${err}")
        exit(1)
    }
    http.server_get(server, "/hello", hello, null)
    started = http.server_start_background(server)
    if started != "" {
        println("cannot serve: ${started}")
        exit(1)
    }
    base = "http://127.0.0.1:${http.server_port(server)}"

    body, gerr = http.get("${base}/hello?name=Ada")
    println("${body} [${gerr}]")
    body2, _ = http.get("${base}/hello")
    println(body2)
    _, missing = http.get("${base}/missing")
    println("a 404 is an error: ${missing != ""}")
    http.server_stop(server)
}
```

```output
hello, Ada []
hello, stranger
a 404 is an error: true
```

A real service calls `http.server_start(server)` instead, which serves
until the process is stopped; [05-http-server](../examples/03-std/05-http-server.ae)
adds middleware, health probes and metrics, and [HTTP server](http-server.md)
is the guide.

### Common mistakes

- **Dropping the error.** `text, _ = fs.read(path)` reads a missing file
  as an empty string. Keep the error until you have decided what a
  failure means for the program.
- **Freeing a JSON value twice.** A value set into an object or pushed
  into an array belongs to it; `json.free` on the root frees it. Free only
  what you parsed or built at the top.
- **Reading a number with the wrong getter.** `json.get_int` on `250.5`
  gives 250. Check `json.type(v)`, or use `json.get_number` for a value
  that may have a fraction.
- **A reserved word as a name.** `reply`, `state`, `message` and `match`
  are keywords, so `reply = json.obj()` does not compile; the error
  suggests a name. A backtick (`` `reply` ``) keeps the word when you need
  it, as for a field named by a protocol.
- **`server_start` where a test needs `server_start_background`.** The
  first never returns, so nothing after it runs.
- **Building a shell command from input.** `os.system("ls ${dir}")` runs
  whatever `dir` says. `os.run_capture(program, args, env)` takes the
  arguments as a list and starts no shell
  ([03-processes](../examples/03-std/03-processes.ae)).

### Exercises

**1. Lines and words.** For the text `"the quick brown fox\njumps over\nthe lazy dog\n"`,
print how many lines and how many words it has.

<details>
<summary>An answer</summary>

```aether,run
import std.string

count_words(text: string) -> int {
    flat = string.replace_all(string.trim(text), "\n", " ")
    words = string.split_to_seq(flat, " ")
    return string.seq_length(words)
}

main() {
    text = "the quick brown fox\njumps over\nthe lazy dog\n"
    lines = string.lines(string.trim(text))
    println("${string.seq_length(lines)} lines, ${count_words(text)} words")
}
```

```output
3 lines, 9 words
```

</details>

**2. The best score.** Parse
`[{"name": "ada", "score": 91}, {"name": "grace", "score": 97}, {"name": "alan", "score": 88}]`
and print who scored highest, and the score.

<details>
<summary>An answer</summary>

```aether,run
import std.json

main() {
    text = <<JSON
[{"name": "ada", "score": 91}, {"name": "grace", "score": 97}, {"name": "alan", "score": 88}]
JSON
    doc, err = json.parse(text)
    if err != "" {
        println(err)
        exit(1)
    }
    defer json.free(doc)

    best = ""
    best_score = -1
    for i in 0..json.array_size(doc) {
        entry, _ = json.array_get(doc, i)
        score_v, _ = json.object_get(entry, "score")
        score = json.get_int(score_v)
        if score > best_score {
            name_v, _ = json.object_get(entry, "name")
            name, _ = json.get_string(name_v)
            best = name
            best_score = score
        }
    }
    println("${best} with ${best_score}")
}
```

```output
grace with 97
```

</details>

**3. An adding service.** Serve `/sum?a=2&b=3`, answering `5`, and a 400
when `a` or `b` is not an integer. Call it both ways from the same program.

<details>
<summary>An answer</summary>

```aether,run
import std.http
import std.string

sum(req: ptr, res: ptr, ud: ptr) {
    a, aerr = string.to_int(http.get_query_param(req, "a"))
    b, berr = string.to_int(http.get_query_param(req, "b"))
    if aerr != "" || berr != "" {
        http.response_set_status(res, 400)
        http.response_set_body(res, "a and b must be integers")
        return
    }
    http.response_set_status(res, 200)
    http.response_set_body(res, "${a + b}")
}

main() {
    server = http.server_create(0)
    defer http.server_free(server)
    err = http.server_bind(server, "127.0.0.1", 0)
    if err != "" {
        println("cannot listen: ${err}")
        exit(1)
    }
    http.server_get(server, "/sum", sum, null)
    started = http.server_start_background(server)
    if started != "" {
        println("cannot serve: ${started}")
        exit(1)
    }
    base = "http://127.0.0.1:${http.server_port(server)}"
    body, _ = http.get("${base}/sum?a=2&b=3")
    println("2 + 3 = ${body}")
    _, bad = http.get("${base}/sum?a=two&b=3")
    println("a word is refused: ${bad != ""}")
    http.server_stop(server)
}
```

```output
2 + 3 = 5
a word is refused: true
```

</details>

---

## 4. C and other languages

[01-libc](../examples/04-interop/01-libc.ae) ·
[02-own-c](../examples/04-interop/02-own-c/main.ae) ·
[03-callbacks](../examples/04-interop/03-callbacks.ae) ·
[04-embedding](../examples/04-interop/04-embedding/greeter.ae) ·
[05-java-host](../examples/04-interop/05-java-host/aether/manifest.ae) ·
[06-limits](../examples/04-interop/06-limits/script.ae)

Aether compiles to C, so C is one declaration away in both directions.
`extern` declares a C function to call; `@source` ships a C file with a
module; `@c_callback` hands an Aether function to C as a function pointer.
The other way, `ae build --emit=obj` (or `--emit=lib`) makes an Aether
file a library a C program links, each function an `aether_<name>`
export.

A program that runs Aether code it does not control bounds it: every
export runs in an execution frame, so a panic, a deadline, a cancel from
another thread or a memory budget ends the call and gives the host an
outcome. A deadline or a cancel lands at the call's next safe point, a
loop head, so code with no loop (straight-line code, or a long C call) runs
on until it returns. Other languages (Lua, Python, Tcl, JavaScript, Go
and more) run under the sandbox of chapter 5 through
[aether-guest-languages](https://github.com/aether-lang-dev/aether-guest-languages),
a separate repository. [C
interoperability](c-interop.md) and [emit=lib](emit-lib.md) are the
references.

### Calling C

`extern` declares a C function by its name and types, and the call is an
ordinary call. `@extern("c_name")` gives a C function an Aether name of
its own:

```aether,run
extern abs(x: int) -> int
extern strtoll(s: string, end: ptr, base: int) -> long // C long long
extern sqrt(x: float) -> float

@extern("strlen") byte_count(s: string) -> size_t

main() {
    println("abs(-42) = ${abs(-42)}")
    println("strtoll(\"ff\", 16) = ${strtoll("ff", null, 16)}")
    println("sqrt(2) = ${sqrt(2.0)}")
    println("byte_count(\"héllo\") = ${byte_count("héllo")}")
}
```

```output
abs(-42) = 42
strtoll("ff", 16) = 255
sqrt(2) = 1.41421
byte_count("héllo") = 6
```

`byte_count` counts bytes, not letters: `é` is two bytes in UTF-8.

### Handing C a function

C that wants a function pointer (a comparator, a handler, a hook) takes an
Aether function by name. `@c_callback` keeps its C symbol visible to the
linker, which a library in another file needs:

```aether,run
extern qsort(base: ptr, count: size_t, size: size_t, compare: ptr)

@c_callback
ascending(a: ptr, b: ptr) -> int {
    x = (a as int[])[0]
    y = (b as int[])[0]
    if x < y {
        return -1
    }
    if x > y {
        return 1
    }
    return 0
}

main() {
    nums = [42, 7, 19, 3]
    qsort(nums, nums.len, sizeof(int), ascending)
    println("${nums[0]} ${nums[1]} ${nums[2]} ${nums[3]}")
}
```

```output
3 7 19 42
```

The array goes to C as a pointer to its elements, so `qsort` sorts the
program's own memory in place. `sizeof(int)` is the size of one element,
in bytes, and `(a as int[])[0]` reads the `int` that `a` points at:
`as int[]` views a `ptr` as an array of `int`.

### Common mistakes

- **A width C does not use.** The compiler writes the C prototype from the
  extern, and no C compiler compares it with the real one, so a wrong width
  is a wrong call, not an error. A C `size_t`, `int64_t` or `long long` is a
  `long` (or `size_t`) here, never an `int`. C's own `long` is 32 bits on
  Windows and 64 elsewhere, so no Aether type matches it everywhere: give
  C you write `int64_t` or `int` instead, and bind a library function
  that takes a `long` with `@c_import`, so its header declares it
  ([C interop, type mapping](c-interop.md#type-mapping)).
- **A `malloc`'d string without `@heap`.** An extern's `-> string` is
  borrowed: the place that stores it copies the characters, and nothing
  frees C's buffer. A C function that returns a string it `malloc`'d must
  say `-> string @heap`, so the string is adopted and freed with its last
  reference; without it, every call leaks
  ([string ownership across the FFI](c-interop.md#string-ownership-across-the-ffi-boundary)).
- **Passing a buffer's data where its handle is wanted.** `std.bytes` and
  the `std.cryptography` modules take the handle `bytes.new()` gives, as a
  `ptr`; `bytes.data(b)` is also a `ptr`, so the wrong one compiles and
  crashes later.
- **A C file the build does not know.** Your own C goes in with
  `@source("shim.c")` at the top of the file, so `ae run` builds it with
  no flags ([02-own-c](../examples/04-interop/02-own-c/main.ae)).

### Exercises

**1. Other bases.** Use C's `strtoll` to read `101010` as binary and `777`
as octal.

<details>
<summary>An answer</summary>

```aether,run
extern strtoll(s: string, end: ptr, base: int) -> long

main() {
    println("101010 in base 2 is ${strtoll("101010", null, 2)}")
    println("777 in base 8 is ${strtoll("777", null, 8)}")
}
```

```output
101010 in base 2 is 42
777 in base 8 is 511
```

</details>

**2. Sorted by size.** Sort `[-9, 4, -1, 7, -3]` with `qsort` by absolute
value, using C's `abs` in the comparator.

<details>
<summary>An answer</summary>

```aether,run
extern qsort(base: ptr, count: size_t, size: size_t, compare: ptr)
extern abs(x: int) -> int

@c_callback
by_size(a: ptr, b: ptr) -> int {
    x = abs((a as int[])[0])
    y = abs((b as int[])[0])
    if x < y {
        return -1
    }
    if x > y {
        return 1
    }
    return 0
}

main() {
    nums = [-9, 4, -1, 7, -3]
    qsort(nums, nums.len, sizeof(int), by_size)
    out = ""
    for i in 0..nums.len {
        out = "${out} ${nums[i]}"
    }
    println("by size:${out}")
}
```

```output
by size: -1 -3 4 7 -9
```

</details>

---

## 5. Containing code

[01-sandbox](../examples/05-containment/01-sandbox.ae) ·
[02-trusted-calls](../examples/05-containment/02-trusted-calls.ae) ·
[03-audit](../examples/05-containment/03-audit.ae) ·
[04-spawn-sandboxed](../examples/05-containment/04-spawn-sandboxed.ae) ·
[05-capsicum](../examples/05-containment/05-capsicum.ae) ·
[06-casper](../examples/05-containment/06-casper.ae)

A sandbox is a list of grants: files it may read or write, environment
variables, programs, network hosts. `sandbox.enforce(grants) callback { ... }`
runs a block under them, and anything not granted is refused, the
refusal recorded where `std.audit` can read it back. A trusted call lets
the block use one service with your authority. A child process can be held
to grants at its own libc calls, and on FreeBSD, Capsicum has the kernel
enforce it. [The containment sandbox](containment-sandbox.md) is the
reference.

### A sandbox around a block

`sandbox.new` lists the grants; `sandbox.enforce` runs a block under them.
Inside it, the std calls check every file, environment variable, program
and host against the list, and the grants end with the block:

```aether,run
import std.fs
import std.sandbox

show(label: string, err: string) {
    verdict = if err == "" { "allowed" } else { "refused" }
    println("  ${label}: ${verdict}")
}

main() {
    dir, err = fs.make_temp_dir("", "tour-sandbox-")
    if err != "" {
        println("no temp dir: ${err}")
        exit(1)
    }
    defer fs.remove_tree(dir)
    config = fs.join_clean(dir, "config.txt")
    secret = fs.join_clean(dir, "secret.txt")
    fs.write(config, "port=8080")
    fs.write(secret, "hunter2")

    worker = sandbox.new("worker") {
        grant_fs_read(config)
    }
    defer sandbox.free(worker)

    println("inside the sandbox:")
    sandbox.enforce(worker) callback {
        _, e1 = fs.read(config)
        show("read config.txt", e1)
        _, e2 = fs.read(secret)
        show("read secret.txt", e2)
        show("write config.txt", fs.write(config, "port=1"))
    }
    println("after it:")
    _, e3 = fs.read(secret)
    show("read secret.txt", e3)
}
```

```output
inside the sandbox:
  read config.txt: allowed
  read secret.txt: refused
  write config.txt: refused
after it:
  read secret.txt: allowed
```

### Names a block cannot see

`hide` and `seal except` work at compile time, on names rather than on
calls. `hide token` makes `token` invisible in the block, and a use of it
does not compile:

```aether,fails
main() {
    token = "s3cr3t"
    {
        hide token
        println(token)
    }
}
```

The compiler says:

```text
error[E0304]: 'token' is hidden in this scope by `hide` or `seal except`
```

`seal except` is the whitelist: the block sees only the names it lists,
and its own locals:

```aether,run
render(name: string) -> string {
    return "<p>${name}</p>"
}

main() {
    token = "s3cr3t"
    user = "Ada"
    {
        seal except user, render, println
        println(render(user))
    }
    println("outside the block the token is still here: ${token != ""}")
}
```

```output
<p>Ada</p>
outside the block the token is still here: true
```

### Common mistakes

- **Expecting the grants to last.** They hold inside the
  `sandbox.enforce` block and end with it, as the last line of the first
  program shows. Code that must stay contained runs inside the block.
- **Taking `hide` for a sandbox.** It stops the block from naming
  something; a function the block can see may still reach it through its
  own scope. The block that hides `fs` can call a visible `load(path)` that
  reads files. Grants are what stop the reading.
- **Counting on the libc layer everywhere.** The std calls check the grants
  on every platform. A C function the program calls through `extern` is
  checked only by the `LD_PRELOAD` layer, which exists on Linux and
  FreeBSD ([the containment sandbox](containment-sandbox.md) has the threat
  model and what each layer covers).
- **Granting more than the job needs.** A grant is a path or a pattern:
  `"${dir}/out/*"` lets a block write under `out/` and nowhere else. Start
  from nothing and add what the job asks for.

### Exercises

**1. Writes in one place.** Let a block write files under `out/` only, and
show that a write beside it is refused.

<details>
<summary>An answer</summary>

```aether,run
import std.fs
import std.sandbox

show(label: string, err: string) {
    verdict = if err == "" { "written" } else { "refused" }
    println("${label}: ${verdict}")
}

main() {
    dir, err = fs.make_temp_dir("", "tour-out-")
    if err != "" {
        println("no temp dir: ${err}")
        exit(1)
    }
    defer fs.remove_tree(dir)
    fs.mkdir_p(fs.join_clean(dir, "out"))

    writer = sandbox.new("writer") {
        grant_fs_write("${dir}/out/*")
    }
    defer sandbox.free(writer)

    sandbox.enforce(writer) callback {
        show("out/report.txt", fs.write(fs.join_clean(dir, "out/report.txt"), "done"))
        show("notes.txt", fs.write(fs.join_clean(dir, "notes.txt"), "no"))
    }
}
```

```output
out/report.txt: written
notes.txt: refused
```

</details>

**2. One variable, not the other.** Set `APP_MODE` and `APP_TOKEN`, and
let a block read the first only.

<details>
<summary>An answer</summary>

```aether,run
import std.os
import std.sandbox

show(name: string) {
    value = os.getenv(name)
    shown = if value == "" { "(not set)" } else { value }
    println("${name} = ${shown}")
}

main() {
    os.setenv("APP_MODE", "production")
    os.setenv("APP_TOKEN", "s3cr3t")

    job = sandbox.new("job") {
        grant_env("APP_MODE")
    }
    defer sandbox.free(job)

    sandbox.enforce(job) callback {
        show("APP_MODE")
        show("APP_TOKEN")
    }
}
```

```output
APP_MODE = production
APP_TOKEN = (not set)
```

</details>

---

## 6. Tools

[01-testing](../examples/06-tooling/01-testing/discount_test.ae) ·
[02-mutation](../examples/06-tooling/02-mutation/mutate.ae) ·
[03-project](../examples/06-tooling/03-project/src/main.ae) ·
[04-lib-path](../examples/06-tooling/04-lib-path/main.ae) ·
[05-ae-help](../examples/06-tooling/05-ae-help/broken.ae)

`std.spec` writes tests (`describe`, `it`, assertions) and `ae test` finds
and runs them; `std.mutation` checks that the tests would notice a change
to the code. A project is a directory with an `aether.toml`, its program in
`src/` and its modules in `lib/`. `ae help` explains what the compiler
found in a script and suggests the fix. [Testing](testing.md) and
[the formatter](formatter.md) cover the rest of the everyday tools.

### A test

A test file is a program: `spec.describe` groups cases, `spec.it` is one
case, and `spec.run_summary` prints the result and gives the exit code
`ae test` reads. Name the file `*_test.ae` (or `test_*.ae`) and `ae test`
finds it:

```aether,run
import std.spec

clamp_percent(p: int) -> int {
    if p < 0 {
        return 0
    }
    if p > 100 {
        return 100
    }
    return p
}

main() {
    fw = spec.init()
    spec.describe(fw, "clamp_percent") {
        spec.it("keeps a percent in range") callback {
            spec.assert_eq(clamp_percent(40), 40, "40")
        }
        spec.it("raises a negative one to 0") callback {
            spec.assert_eq(clamp_percent(-5), 0, "-5")
        }
        spec.it("lowers one over 100 to 100") callback {
            spec.assert_eq(clamp_percent(150), 100, "150")
        }
    }
    return spec.run_summary(fw)
}
```

```output
clamp_percent
    ✓ keeps a percent in range
    ✓ raises a negative one to 0
    ✓ lowers one over 100 to 100

  3 passing
```

In a project the code under test is a module the test imports, as in
[01-testing](../examples/06-tooling/01-testing/discount_test.ae).

### Common mistakes

- **A test that has never failed.** Written beside the code, a test can
  pass for the wrong reason. Break the code (flip a `<`, drop a line) and
  watch the test fail before you trust it; `std.mutation` does that for
  you, one change at a time ([02-mutation](../examples/06-tooling/02-mutation/mutate.ae)).
- **Testing only the happy path.** Most bugs live in the refusals: the
  empty input, the number out of range, the missing file. A function that
  returns an error deserves a test per error.
- **Waiting on a full build to see a type error.** `ae check file.ae`
  type-checks without compiling the C, and `ae help file.ae` explains what
  went wrong and suggests the fix.
- **Unformatted code.** `ae fmt` writes the one layout the project uses;
  `ae fmt --check` fails when a file differs, which is how CI runs it.

### Exercises

**1. A slug.** Write `slug(title)` (lower case, commas dropped, spaces as
dashes) and test it on `"Hello World"` and `"  Actors, Messages "`.

<details>
<summary>An answer</summary>

```aether,run
import std.spec
import std.string

slug(title: string) -> string {
    lower = string.to_lower(string.trim(title))
    no_commas = string.replace_all(lower, ",", "")
    return string.replace_all(no_commas, " ", "-")
}

main() {
    fw = spec.init()
    spec.describe(fw, "slug") {
        spec.it("lowers and joins with dashes") callback {
            spec.assert_str_eq(slug("Hello World"), "hello-world", "two words")
        }
        spec.it("drops commas and outer spaces") callback {
            spec.assert_str_eq(slug("  Actors, Messages "), "actors-messages", "a comma")
        }
    }
    return spec.run_summary(fw)
}
```

```output
slug
    ✓ lowers and joins with dashes
    ✓ drops commas and outer spaces

  2 passing
```

</details>

**2. The refusals.** Write `parse_port(text) -> (int, string)` that takes
1 to 65535, and test a good port, one out of range and a word.

<details>
<summary>An answer</summary>

```aether,run
import std.spec
import std.string

parse_port(text: string) -> (int, string) {
    n, err = string.to_int(text)
    if err != "" {
        return 0, "not a number: ${text}"
    }
    if n < 1 || n > 65535 {
        return 0, "out of range: ${n}"
    }
    return n, ""
}

main() {
    fw = spec.init()
    spec.describe(fw, "parse_port") {
        spec.it("reads a port") callback {
            port, err = parse_port("8080")
            spec.assert_eq(port, 8080, "the value")
            spec.assert_str_eq(err, "", "no error")
        }
        spec.it("refuses a number out of range") callback {
            _, err = parse_port("99999")
            spec.assert_str_eq(err, "out of range: 99999", "the error")
        }
        spec.it("refuses a word") callback {
            _, err = parse_port("http")
            spec.assert_str_eq(err, "not a number: http", "the error")
        }
    }
    return spec.run_summary(fw)
}
```

```output
parse_port
    ✓ reads a port
    ✓ refuses a number out of range
    ✓ refuses a word

  3 passing
```

</details>

---

## 7. Programs

[01-word-count](../examples/07-applications/01-word-count/main.ae) ·
[02-chat-room](../examples/07-applications/02-chat-room.ae) ·
[03-build-supervisor](../examples/07-applications/03-build-supervisor.ae) ·
[04-calculator](../examples/07-applications/04-calculator.ae)

The last part puts the others together: a word counter (files, sorting,
errors), a chat room (actors keeping each other in state), a build
supervisor (a process with a deadline and nothing left behind) and a
terminal calculator (a builder DSL with closures). Read them for how the
pieces fit, then write your own.

### Putting it together

This one uses each chapter so far: strings from the standard library, an
actor that keeps state, messages sent in order, and an ask (`?`) that waits
for the actor's answer. Every line is sent before the ask, from the same
sender, so the answer counts them all:

```aether,run
import std.string

message Line {
    text: string
}

message Total {}

message Summary {
    text: string
}

actor Counter {
    state lines = 0
    state words = 0

    receive {
        Line(text) -> {
            lines = lines + 1
            words = words + string.seq_length(string.split_to_seq(string.trim(text), " "))
        }
        Total -> {
            reply Summary { text: "${lines} lines, ${words} words" }
        }
    }
}

main() {
    counter = spawn(Counter())
    rest = string.lines("the quick brown fox\njumps over\nthe lazy dog")
    while string.seq_is_empty(rest) == 0 {
        counter ! Line { text: string.seq_head(rest) }
        rest = string.seq_tail(rest)
    }
    summary = counter ? Total {}
    println(summary)
}
```

```output
3 lines, 9 words
```

[Build a service](build-a-service.md) goes further, step by step: a
project, an HTTP endpoint backed by an actor, tests, a sandbox and a
release build.

### Common mistakes

- **Shared state outside the actors.** A module `var` written from two
  actors needs care; state an actor owns needs none. Put what changes in
  an actor and send it messages.
- **Reading a result before it exists.** A send does not wait. Ask (`?`)
  when you need the answer, or `wait_for_idle()` when you need every actor
  done.
- **A long blocking call inside a handler.** A handler runs on a scheduler
  thread until it returns, so one that sleeps or waits on the network holds
  up its own messages and every actor sharing that thread. Hand blocking
  work to [`std.worker`](../std/worker/README.md), a thread pool outside
  the scheduler.
- **One big `main`.** Split by what changes together: a module per concern
  under `lib/`, the program in `src/main.ae`, tests beside them
  ([03-project](../examples/06-tooling/03-project/src/main.ae)).

### Exercises

**1. The longest line.** Change the counter to also report the longest
line.

<details>
<summary>An answer</summary>

```aether,run
import std.string

message Line {
    text: string
}

message Total {}

message Summary {
    text: string
}

actor Counter {
    state lines = 0
    state longest = ""

    receive {
        Line(text) -> {
            lines = lines + 1
            if string.length(text) > string.length(longest) {
                longest = text
            }
        }
        Total -> {
            reply Summary { text: "${lines} lines, the longest is \"${longest}\"" }
        }
    }
}

main() {
    counter = spawn(Counter())
    rest = string.lines("the quick brown fox\njumps over\nthe lazy dog")
    while string.seq_is_empty(rest) == 0 {
        counter ! Line { text: string.seq_head(rest) }
        rest = string.seq_tail(rest)
    }
    summary = counter ? Total {}
    println(summary)
}
```

```output
3 lines, the longest is "the quick brown fox"
```

</details>

**2. Two counters.** Give alternate lines to two counters and add up their
word counts.

<details>
<summary>An answer</summary>

```aether,run
import std.string

message Line {
    text: string
}

message Words {}

actor Counter {
    state words = 0

    receive {
        Line(text) -> {
            words = words + string.seq_length(string.split_to_seq(string.trim(text), " "))
        }
        Words -> {
            reply words
        }
    }
}

main() {
    left = spawn(Counter())
    right = spawn(Counter())
    rest = string.lines("the quick brown fox\njumps over\nthe lazy dog\nand runs away")
    i = 0
    while string.seq_is_empty(rest) == 0 {
        line = string.seq_head(rest)
        if i % 2 == 0 {
            left ! Line { text: line }
        } else {
            right ! Line { text: line }
        }
        i = i + 1
        rest = string.seq_tail(rest)
    }
    a = left ? Words {}
    b = right ? Words {}
    println("${a} + ${b} = ${a + b} words")
}
```

```output
7 + 5 = 12 words
```

</details>

### After the path

The path ends with [Rosetta Code tasks](../examples/README.md#8-rosetta-code):
classic problems (FizzBuzz, the N queens, quicksort, Levenshtein distance)
solved in Aether, with their length beside the Go and Python solutions.
They are good exercises too: try one before reading its file.

## Quick reference

```aether,fragment
// Values
x = 42                         // a local's type comes from its value
long big = 3_000_000_000       // or is written before the name
const LIMIT = 10
name = "Ada"
println("${name} is ${x}")     // interpolation

// Control flow
if x > 10 { ... } else if x > 5 { ... } else { ... }
kind = if x > 10 { "big" } else { "small" }
while x > 0 { x = x - 1 }
for i in 0..10 { ... }         // 0 to 9
for item in xs { ... }

// Functions
add(a: int, b: int) -> int { return a + b }
square(x: int) -> x * x
split(n: int) -> (int, int) { return n / 2, n % 2 }
greet(name: string, greeting: string = "Hello") -> string { ... }
fact(0) -> 1
fact(n) when n > 0 -> n * fact(n - 1)

// Data
struct Point { x: int y: int }
p = Point { x: 1, y: 2 }
enum Color { Red, Green }
type Shape = Circle | Rect
area = match s { Circle -> ... Rect -> ... }
int? maybe = none
v = maybe ?? 0

// Failure
parse(s: string) -> int! { ... return 0, "why" }
n = parse("7") or 0
try { ... } catch msg { ... }
defer list.free(items)

// Actors
message Add { n: int }
message Total {}
actor Counter {
    state total = 0
    receive {
        Add(n) -> { total = total + n }
        Total() -> { reply total }
    }
}
c = spawn(Counter())
c ! Add { n: 5 }               // send
int t = c ? Total {}           // ask
wait_for_idle()
```

## Where next

- [Language reference](language-reference.md): every construct, in full.
- [Memory management](memory-management.md): the ownership rules.
- [Actor concurrency](actor-concurrency.md): how the runtime delivers,
  orders and ends.
- [Glossary](glossary.md): the words, defined.
