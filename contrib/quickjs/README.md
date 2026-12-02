# contrib.quickjs: QuickJS, embedded

Modern JavaScript (ES2023: classes with private fields, async/await and
promises, `Map`/`Set`, `?.`, `??`, spread, modules) run inside an Aether
program, by [quickjs-ng](https://github.com/quickjs-ng/quickjs), the
maintained fork of Fabrice Bellard's QuickJS. The engine compiles into the
program from source, natively or with `ae build --target=<triple>`.

```aether
import contrib.quickjs

main() {
    q = quickjs.runtime(8192, 0)            // 8 MB heap cap, default stack
    quickjs.set_deadline_ns(q, quickjs.now_ns() + 100000000)   // stop JS 100 ms from now

    add = quickjs.function(q, "add", 2, | q: ptr, this_h: int, args: int | {
        return quickjs.new_int(q, quickjs.arg_int(q, args, 0) + quickjs.arg_int(q, args, 1))
    })
    quickjs.set_global(q, "add", add)
    quickjs.release(q, add)

    v, err = quickjs.eval(q, "add(2, 3) * 10", "demo.js")
    if err != "" { println(err); return }
    println(quickjs.to_int(q, v))           // 50
    quickjs.release(q, v)
    quickjs.dispose(q)
}
```

## The model

- **A runtime** (`quickjs.runtime(memory_kb, stack_kb)`) is one QuickJS
  runtime with one context, used from one thread at a time.
  `quickjs.dispose` frees it and everything it still holds.
- **Values are handles** (ints). Every function that returns one gives the
  caller a reference to `quickjs.release`, or to return from a host
  function, which hands it to the engine. `quickjs.handles(q)` is 0 when
  everything taken has been released, which makes leaks a one-line test.
  A `JSValue` never crosses into Aether: on 64-bit targets it is a 16-byte
  struct, returned in registers on some ABIs and through memory on others.
- **Host functions** are Aether closures,
  `|q: ptr, this_h: int, args: int|`, returning a handle, 0 for undefined,
  or `quickjs.throw_error(q, kind, message)`. `args` is an array of the
  arguments; `arg_int`, `arg_float`, `arg_string`, `arg_bool` read it
  without leaving handles behind. One C dispatcher serves them all, so
  there is no C to write per function.
- **Errors** come back as `(value, error)`: the error is the exception's
  text with its stack, e.g. `TypeError: cannot read property 'x' of null`,
  for showing a person (`quickjs.last_error(q)` is the same text). An
  `InternalError` (out of memory, interrupted, a host function that failed
  without throwing) cannot be caught by the script, so it always reaches the
  host.
- **The exception itself**: `quickjs.last_exception(q) -> int` is the value
  the last failure threw, as a new handle the caller releases, so its parts
  are read apart rather than cut out of the text (a message can itself hold
  a newline, or `"\n    at "`):

  ```aether
  _v, err = quickjs.eval(q, "throw new TypeError('bad\\nvalue')", "x.js")
  e = quickjs.last_exception(q)          // 0: the failure had no value
  m, _me = quickjs.get(q, e, "message")  // "bad\nvalue", whole
  quickjs.release(q, m)
  quickjs.release(q, e)
  ```

  Ownership: the handle is the caller's (release it, or return it from a
  host function, which hands it to the engine; `dispose` frees it
  otherwise). A later failure does not change a handle already taken, only
  what the next call returns. It is 0 when the failure had no value behind
  it: the host's own refusal (`TypeError: not a function`, a filename
  holding a NUL) or a heap too full to make the error.
- **Strings**: `quickjs.to_string(q, h) -> (string, string)` is
  `String(h)`, which runs a `toString` and can throw (a Symbol, a throwing
  or interrupted `toString`): `("", error)` then, so an empty string is told
  apart from a failure. `arg_string` stays a plain string, `""` when the
  argument has none. Strings cross by their length both ways: see below.

## Strings, NUL and UTF-8

An Aether `string` carries its length, and so does a JavaScript string, so
every string crossing the module is carried whole, NUL bytes included:

- **Going in**: `new_string`, `eval`, `eval_async`, `eval_module`,
  `parse_json`, `throw_error`'s message, `function`'s name and the property
  names of `get`, `set`, `get_global` and `set_global` all take every byte of
  the string. A script holding a NUL runs all of it (a NUL inside a string
  literal is a character; outside one it is a `SyntaxError`, as JavaScript
  says), JSON holding one is a parse error, and a name holding one is a
  different key from the name cut at it.
- **Refused**: a filename holding a NUL. The engine takes it as a C string
  and would put a shorter name in every stack, so `eval` returns
  `(0, "TypeError: eval: the filename holds a NUL")` instead.
- **Coming out**: `to_string`, `arg_string`, `to_json`, `last_error` and the
  error half of every `(value, error)` keep every byte, a NUL in an error's
  message included (`throw new Error('x\0y')` reads back as `Error: x\0y`).

UTF-8 fidelity, explicitly:

| what | in (Aether to JavaScript) | out (JavaScript to Aether) |
|---|---|---|
| a character outside the BMP (U+1F600) | 4 UTF-8 bytes become one code point, a surrogate pair | a surrogate pair becomes 4 UTF-8 bytes |
| a lone surrogate (`'\uD800'`) | cannot be written in UTF-8 | U+FFFD (`EF BF BD`): what the module hands out is always valid UTF-8 |
| bytes that are not UTF-8 (`"\xff"`) | U+FFFD for each bad byte (the engine's rule) | cannot happen |

The engine itself writes a lone surrogate as its WTF-8 bytes (`ED A0 80`),
which are not UTF-8; the module turns each into U+FFFD, the same three
bytes' room. JSON is the lossless route for one: `to_json` writes it as an
escape (`"\ud800"`), and `parse_json` reads that back as the surrogate.

## Bytes

A `Uint8Array` (or `Uint8ClampedArray`) is how a script hands the host
pixels or a file, and how the host hands one back, without a string in
between (`arg_string` stringifies a typed array as `"1,2,3"`) or a handle
per element.

- `quickjs.bytes_of(q, h) -> (ptr, int)`: the array's bytes, its own window
  of its buffer (`a.subarray(4)` starts at `a[4]`), as a pointer into the
  engine's memory and a count; `(null, -1)` when `h` is not one, or its
  buffer is detached. No copy: read or copy the bytes before JavaScript runs
  again (a script can resize or detach the buffer), and never free them.
- `quickjs.arg_bytes(q, args, i) -> (ptr, int)`: the same for a host
  function's argument `i`, valid while the host function runs.
- `quickjs.new_uint8array(q, data, n) -> int`: a new `Uint8Array` holding a
  copy of the `n` bytes at `data` (a raw pointer, `bytes.data(b)` for a
  `std.bytes` buffer), so the host's buffer can be freed at once.

```aether
sum = quickjs.function(q, "sum", 1, | q: ptr, this_h: int, args: int | {
    p, n = quickjs.arg_bytes(q, args, 0)
    if n < 0 { return quickjs.throw_error(q, "TypeError", "sum: a Uint8Array") }
    t = 0
    i = 0
    while i < n {
        t = t + mem.get_byte(p, i)
        i = i + 1
    }
    return quickjs.new_int(q, t)
})
```

## Limits

- The interrupt, below: a deadline, a poll budget and cancel/stop cells that
  stop running JavaScript with `InternalError: interrupted`; the runtime
  stays usable.
- `quickjs.runtime(memory_kb, ...)`: allocation past the cap fails with
  `InternalError: out of memory`.
- `stack_kb` caps the JavaScript stack (`RangeError: Maximum call stack
  size exceeded`).

## Interrupting JavaScript

When JavaScript stops is the host's decision, per runtime, and nothing
resets it behind the host's back:

- `quickjs.set_deadline_ns(q, ns)`: JavaScript running at or after `ns`, an
  absolute time on `quickjs.now_ns()`'s monotonic clock (the same clock as
  `os.now_monotonic_ns()`, `QueryPerformanceCounter` on Windows), is stopped,
  in this entry and every later one, until the host moves it or calls
  `quickjs.clear_deadline(q)`. `quickjs.deadline_ns(q)` reads it (0: none).
- `quickjs.set_cancel_cell(q, cell)`: a `std.sync` cell
  (`sync.atomic_new(0)`) whose nonzero value stops JavaScript. Any thread may
  set it: an Esc key, a SIGINT watch, a watchdog.
- `quickjs.set_poll_budget(q, polls)`: a budget of work rather than time
  (below). `quickjs.clear_poll_budget(q)` removes it; `quickjs.poll_budget(q)`
  reads what is left (0: spent, -1: none).
- `quickjs.set_stop_cell(q, cell)`: a second cell, reported apart from a
  cancel, for a stop that is not the user's (a replay that diverged from
  its recording, whose outcome is what the script threw, not "canceled").
- `quickjs.interrupted(q) -> int`: why JavaScript was first stopped since
  the runtime was made or `quickjs.clear_interrupted(q)`:
  `quickjs.INTERRUPTED_NONE` (0), `INTERRUPTED_DEADLINE` (1),
  `INTERRUPTED_CANCEL` (2), `INTERRUPTED_STOP` (3), `INTERRUPTED_BUDGET` (4).
  When several hold at once, a cancel is reported over a deadline, a
  deadline over a spent budget, and all three over a stop. The reason stays
  while the host reads errors and values afterwards.

Every entry honours them: an eval, a call, `run_jobs`, and the conversions
that can run JavaScript (`to_string` running a `toString`, `to_int` a
`valueOf`, `get` a getter, `length`, `keys`). The interrupt is uncatchable
by the script. In an `eval_async` script it is not a rejection: before the
first `await` the eval returns the error, after it `run_jobs` does, and the
promise stays pending. QuickJS polls every 10,000 counted steps (see the poll budget below), so a
busy loop stops within microseconds of a cell being set; a regexp polls on
its own counter, so a runaway backtracking regexp is stopped too. One long
native call that does not iterate in the engine (a huge
`String.prototype.repeat`, say) is not interrupted midway.

### A budget of work: polls

A deadline stops a script after so much time, which a slow machine and a
fast one reach after different amounts of work. `set_poll_budget(q, n)`
stops it after so much work, the same everywhere: the unit is the engine's
interrupt poll. quickjs-ng (0.18.0) polls once every 10,000 counted steps,
where a step is a JavaScript function call, a jump the interpreter takes or
tests (each loop iteration, each `if`), an element step of a built-in that
iterates (`find`, `map`, `sort`, ...) or a step of a proxy chain; a regexp
polls once every 10,000 of its own backtracking steps. Each poll spends one
of the budget, and the poll that leaves none stops JavaScript. So:

- a budget of `n` stops JavaScript after between `(n - 1) * 10000` and
  `n * 10000` counted steps from when it is set; in a fresh runtime, which
  polls at its first step, exactly `(n - 1) * 10000` (`for (;;) i++` takes
  one step per iteration and stops at `i == 100000` under a budget of 11);
- it is spent across entries, like the deadline, until the host sets it
  again or clears it, and a spent budget (0) stops the next poll;
- straight-line code with no call and no jump is not counted (it is finite),
  and one native call that does not iterate in the engine (a huge
  `String.prototype.repeat`, say) is one step.

A budget in polls is what the Lua, Python and Tcl bridges call an
instruction limit's `every`: a guest-language bridge can offer
`vm_set_instruction_limit(vm, budget, every)` as `ceil(budget / 10000)` polls.

A budget of JavaScript time across many entries, which pauses while the
host waits on other work, is the host setting the deadline when JS starts
and taking the time spent off what is left when it stops:

```aether
quickjs.set_deadline_ns(q, quickjs.now_ns() + remaining)
started = quickjs.now_ns()
_n, err = quickjs.run_jobs(q)
quickjs.clear_deadline(q)
remaining = remaining - (quickjs.now_ns() - started)
if quickjs.interrupted(q) == quickjs.INTERRUPTED_CANCEL { println("canceled") }
```

Threads and ownership: the cells are read with an acquire load and may be
written from any thread. Everything else, the deadline included, belongs to
the thread running the runtime. The cells stay the host's: free them
(`sync.atomic_free`) after `quickjs.dispose`, or after unsetting them with
`null`. There is no process-wide state: every runtime has its own deadline,
cells and reason.

## Promises and actors

A script that `await`s runs until it waits, and carries on when the promise
it waits on settles and the job queue runs. That fits work done elsewhere,
on an actor or a `std.worker`:

```aether
// In a host function: hand the script a promise, keep its settlers.
pending = quickjs.new_promise(q)            // { promise, resolve, reject }
p, _e = quickjs.get(q, pending, "promise")
return p

// Later, when the answer arrives (on the runtime's thread):
resolve, _e = quickjs.get(q, pending, "resolve")
_r, _e2 = quickjs.call(q, resolve, 0, args_array)
_n, _e3 = quickjs.run_jobs(q)               // the script's await continues
```

### A script that awaits, and its value

`quickjs.eval` runs a script and gives its completion value, but a
top-level `await` is a SyntaxError there; `quickjs.eval_module` allows the
`await` but a module has no completion value. `quickjs.eval_async(q, code,
filename) -> (int, string)` does both (`JS_EVAL_FLAG_ASYNC`): it returns a
promise that settles, as `run_jobs` runs what the awaits queued, to
`{ value: <the completion value> }`, or is rejected with what the script
threw (before its first `await` too). Only a script that does not parse is
an error rather than a promise.

```aether
p, err = quickjs.eval_async(q, "const x = await Promise.resolve(2); x * 21", "run.js")
_n, _e = quickjs.run_jobs(q)
if quickjs.promise_state(q, p) == quickjs.PROMISE_FULFILLED {
    r, _e2 = quickjs.promise_result(q, p)       // { value: 42 }
    v, _e3 = quickjs.get(q, r, "value")
    println(quickjs.to_int(q, v))               // 42
    quickjs.release(q, v)
    quickjs.release(q, r)
}
quickjs.release(q, p)
```

A host that holds a promise (one a script returned, or `eval_async`'s) can
ask how it stands without running any JavaScript:

- `quickjs.promise_state(q, h) -> int`: `quickjs.PROMISE_PENDING` (0),
  `PROMISE_FULFILLED` (1), `PROMISE_REJECTED` (2), or
  `PROMISE_NOT_A_PROMISE` (-1) for anything else, a thenable included.
- `quickjs.promise_result(q, h) -> (int, string)`: what a settled promise
  holds, its value or the reason it was rejected with, as a handle to
  release; `(0, error)` for a pending promise or something that is not one.

Callbacks work too: hold a JavaScript function's handle and
`quickjs.call` it when the answer comes. JavaScript runs on one thread
either way; actors are where the concurrency is.

## What a script can reach

Only what the host gives it. quickjs-ng's `quickjs-libc` (the `std` and
`os` modules: files, processes, sockets) is in the amalgamation behind
`QJS_BUILD_LIBC`, which this module never defines, and there is no
`require` or Node API. File, network and process access exist only as
host functions you write. A script that loops forever or grows without
bound is stopped by the interrupt and the limits above.

## C on the engine's own values

Aether code holds handles and never a `JSValue`. A program whose C must
read many JavaScript values a call (a native fast path for a hot
JavaScript function, checking every assumption before it stands in for
the script) gets two things, declared in `aether_quickjs.h`:

- **Raw host functions.** `quickjs.raw_function(q, name, arity, fn, data,
  fin)` makes a function whose body is a C `AeQjsRawFn`, called with the
  engine's own `this` and arguments (no handle, no arguments array) and
  `data`; `fin`, if not null, runs once at `dispose`, before the context
  goes. `quickjs.context(q)` is the runtime's `JSContext`.
- **Readers that run nothing.** `JS_GetFastArray` (a dense Array's own
  element storage), `JS_GetTypedArrayData` (a typed array's storage, its
  type and length; false, never a throw, for a detached, shared or
  out-of-bounds one), `JS_GetOwnDataPropertyFast` and
  `JS_GetOwnWritableDataPropertyFast` (an own data property, from the
  shape), `JS_LookupDataPropertyFast` and `JS_LookupAbsentFast` (a lookup
  along a chain of ordinary objects), `JS_StringIsLatin1`,
  `JS_IsClosureOf` and `JS_GetClosureVar` (a closure made by a known
  function's code, and what it captured), and `JS_GlobalLexicalHas`. Each
  reads quickjs-ng's private structures, so each is compiled in this
  module's own translation unit; none runs a getter, setter or proxy
  trap, and where the answer would need one it says "no" or "ask the
  slow way".

Such C includes `amalgamation/quickjs.h` and `aether_quickjs.h`, and is
trusted as any C linked into the program is. `test_quickjs_raw.ae` holds
each reader to real values (holes, accessors, proxies, frozen arrays,
detached and immutable buffers), counting the getters and traps that ran.

## Build

Nothing to configure: `module.ae`'s `@source("aether_quickjs.c")`
compiles the engine into the program (about 7 s the first time per
target), natively or for `ae build --target=<triple>`.

The engine is quickjs-ng's own single-file amalgamation (a release asset),
pinned in `amalgamation.lock` (version **0.18.0**) and fetched by
`scripts/fetch-quickjs-amalgamation.sh` into `contrib/quickjs/amalgamation/`
(gitignored), the way `contrib.sqlite` pins SQLite's. Release archives ship
it, so an installed toolchain needs no network. In a source checkout, run
the script once. To move to a new quickjs-ng release, change the lock's
three values, run the script and `contrib/quickjs/test_quickjs.ae`, and
update the version here.

The script applies `contrib/quickjs/patches/*.patch` after the checksum:
upstream fixes the pinned release does not have yet, each naming its
upstream commit. Today that is one, quickjs-ng e22ce4de43 (#1826): in 0.18.0
`find`, `findIndex`, `findLast` and `findLastIndex` released an element a
second time when a deadline, cancel or stop interrupted them between two
elements. When bumping the lock, drop each patch the new release contains;
one that no longer applies fails the fetch rather than being skipped.

## Tested on

macOS arm64, Linux x86_64 and arm64 (glibc), FreeBSD 15 amd64, and Windows
x86_64 (cross-built with zig, run under Wine); leak-clean under valgrind.

## License

quickjs-ng is MIT licensed (Copyright Fabrice Bellard, Charlie Gordon, and
the quickjs-ng contributors); the amalgamation carries its notice.
