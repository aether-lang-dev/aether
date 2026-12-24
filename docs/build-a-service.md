# Build a service

This guide builds one small program from an empty directory: an HTTP
service that keeps notes. Each step adds one idea, and each program on the
page is compiled by CI; the ones followed by their output are run and
compared. It assumes the first two chapters of [the tutorial](tutorial.md)
(the language and actors) and an installed `ae` ([Getting
Started](getting-started.md)).

Both versions of the HTTP handlers below compile with
[Aether 0.1023.0](https://github.com/aether-lang-dev/aether/releases/tag/v0.1023.0)
on Windows x86-64. To compare a newer compiler with that release, first
record `ae version` and check `ae version installed`. Use
`ae install v0.1023.0` if it is missing, then `ae use v0.1023.0`.
Check `ae version` in a new terminal. To switch back, use `ae use` with
your previous version. The [active toolchain](getting-started.md#version-management)
applies to other projects too.

1. [A project](#1-a-project)
2. [An endpoint](#2-an-endpoint)
3. [State in an actor](#3-state-in-an-actor)
4. [A test](#4-a-test)
5. [A sandbox for what it writes](#5-a-sandbox-for-what-it-writes)
6. [A release build](#6-a-release-build)
7. [Where next](#7-where-next)

## 1. A project

```bash
ae init notes
cd notes
ae run
```

`ae init` makes `aether.toml` (the package: its name, version and
dependencies), `src/main.ae` (the program), `tests/main_test.ae` (a first
test), a `README.md` and a `.gitignore`.
`ae run` in the directory builds `src/main.ae` and runs it:

```text
Hello from notes!
```

## 2. An endpoint

Put this in `src/main.ae`. A handler takes the request and fills the
response; `server_get` routes a path to it; `server_start` serves until the
process is stopped:

```aether
import std.http

health(req: ptr, res: ptr, ud: ptr) {
    http.response_set_status(res, 200)
    http.response_set_header(res, "Content-Type", "text/plain")
    http.response_set_body(res, "ok")
}

main() {
    server = http.server_create(8080)
    defer http.server_free(server)
    http.server_set_host(server, "127.0.0.1") // this machine only
    http.server_get(server, "/health", health, null)
    err = http.server_start(server)
    if err != "" {
        println("cannot serve: ${err}")
        exit(1)
    }
}
```

Run `ae run` in the project directory. Wait for
`Server running at http://127.0.0.1:8080` before sending a request.
In a second terminal, check the endpoint. In Windows PowerShell 5.1,
use `curl.exe` for each `curl` command in this guide.

```bash
curl http://127.0.0.1:8080/health     # ok
```

Press Ctrl+C in the first terminal to free port 8080 for the next step.

`server_set_host` keeps the service on this machine. Leave it out, and the
server listens on every interface, which a service exposed on purpose
wants and a development copy does not.

## 3. State in an actor

The notes live in an actor. It handles one message at a time, so two
requests can update the same list without taking a lock in the handler.
A handler reaches the actor through `ud`, the per-route pointer each route
passes back to its handler ([handler context](http-handler-context.md)),
and asks it with `?`, so the response waits for the actor's answer:

```aether
import std.http
import std.json
import std.string

message Add {
    text: string
}

message Added {
    count: int
}

message ListNotes {}

message Listing {
    body: string
}

actor Notes {
    state items = json.arr()

    receive {
        Add(text) -> {
            json.push(items, json.str(text))
            reply Added { count: json.array_size(items) }
        }
        ListNotes -> {
            body, _ = json.encode(items)
            reply Listing { body: body }
        }
    }
}

struct App {
    notes: actor_ref
}

add_note(req: ptr, res: ptr, ud: ptr) {
    app = ud as *App
    text = string.trim(http.request_body(req))
    if text == "" {
        http.response_set_status(res, 400)
        http.response_set_body(res, "a note needs text")
        return
    }
    n, err = app.notes ? Add { text: text }
    if err != "" {
        http.response_set_status(res, 503)
        http.response_set_body(res, "could not confirm the write")
        return
    }
    http.response_set_status(res, 201)
    http.response_set_body(res, "note ${n}")
}

list_notes(req: ptr, res: ptr, ud: ptr) {
    app = ud as *App
    body, err = app.notes ? ListNotes {}
    if err != "" {
        http.response_set_status(res, 503)
        http.response_set_body(res, "notes unavailable")
        return
    }
    http.response_set_status(res, 200)
    http.response_set_header(res, "Content-Type", "application/json")
    http.response_set_body(res, body)
}

main() {
    app = heap.new(App)
    app.notes = spawn(Notes())

    server = http.server_create(8080)
    defer http.server_free(server)
    http.server_set_host(server, "127.0.0.1") // this machine only
    http.server_post(server, "/notes", add_note, app)
    http.server_get(server, "/notes", list_notes, app)
    err = http.server_start(server)
    if err != "" {
        println("cannot serve: ${err}")
        exit(1)
    }
}
```

Replace `src/main.ae` with the program above. Start it with `ae run`
and wait for the server to start. Use the second terminal again.

```bash
curl -X POST --data "buy milk" http://127.0.0.1:8080/notes       # note 1
curl -X POST --data "call the bank" http://127.0.0.1:8080/notes  # note 2
curl -i -X POST --data "  " http://127.0.0.1:8080/notes          # HTTP/1.1 400 Bad Request
curl http://127.0.0.1:8080/notes                                 # ["buy milk","call the bank"]
```

Stop the server with Ctrl+C. Restart it and repeat the GET request.
The result is `[]` because the notes lived in the previous actor's memory.
Stop the server again before continuing.

Three choices in it are worth keeping:

- **A 201 means the actor confirmed the write.** A send returns immediately.
  An [ask with two results](language-reference.md#ask-pattern-request-reply)
  gives the reply and an error string. If the actor dies or the ask times
  out, both handlers return 503. With only one result, a missing reply
  would look like note number zero or an empty response. A timeout leaves
  the write's outcome uncertain, so retrying it could add the note twice.
- **A bad request is answered, not crashed on.** An empty note gets a 400
  and a reason.
- **The JSON array belongs to the actor.** It is built in the actor's
  `state` and only the actor touches it; `json.encode` gives the handler a
  string of its own.

## 4. A test

A test starts the same server on a free port (0), in the background, and
calls it. The last case ends the actor while the HTTP server is still
listening. The client should see 503 for both reads and writes.
`std.spec` groups the cases and gives `ae test` its verdict.

Replace the contents of `tests/main_test.ae` with the following program.
Leave `src/main.ae` in place. The test starts its own server and includes
a copy of the handlers. Run `ae run tests/main_test.ae` from the project
directory to see the four individual results below.

```aether,run
import std.actors
import std.http
import std.json
import std.spec
import std.string

message Add {
    text: string
}

message Added {
    count: int
}

message ListNotes {}

message Listing {
    body: string
}

actor Notes {
    state items = json.arr()

    receive {
        Add(text) -> {
            json.push(items, json.str(text))
            reply Added { count: json.array_size(items) }
        }
        ListNotes -> {
            body, _ = json.encode(items)
            reply Listing { body: body }
        }
    }
}

struct App {
    notes: actor_ref
}

add_note(req: ptr, res: ptr, ud: ptr) {
    app = ud as *App
    text = string.trim(http.request_body(req))
    if text == "" {
        http.response_set_status(res, 400)
        http.response_set_body(res, "a note needs text")
        return
    }
    n, err = app.notes ? Add { text: text }
    if err != "" {
        http.response_set_status(res, 503)
        http.response_set_body(res, "could not confirm the write")
        return
    }
    http.response_set_status(res, 201)
    http.response_set_body(res, "note ${n}")
}

list_notes(req: ptr, res: ptr, ud: ptr) {
    app = ud as *App
    body, err = app.notes ? ListNotes {}
    if err != "" {
        http.response_set_status(res, 503)
        http.response_set_body(res, "notes unavailable")
        return
    }
    http.response_set_status(res, 200)
    http.response_set_header(res, "Content-Type", "application/json")
    http.response_set_body(res, body)
}

main() {
    app = heap.new(App)
    app.notes = spawn(Notes())

    server = http.server_create(0)
    defer http.server_free(server)
    err = http.server_bind(server, "127.0.0.1", 0)
    if err != "" {
        println("cannot listen: ${err}")
        exit(1)
    }
    http.server_post(server, "/notes", add_note, app)
    http.server_get(server, "/notes", list_notes, app)
    started = http.server_start_background(server)
    if started != "" {
        println("cannot serve: ${started}")
        exit(1)
    }
    base = "http://127.0.0.1:${http.server_port(server)}"

    fw = spec.init()
    spec.describe(fw, "the notes service") {
        spec.it("adds a note") callback {
            body, err = http.post("${base}/notes", "buy milk", "text/plain")
            spec.assert_str_eq(body, "note 1", "the answer")
            spec.assert_str_eq(err, "", "no error")
        }
        spec.it("refuses an empty note") callback {
            _, err = http.post("${base}/notes", "   ", "text/plain")
            spec.assert_true(err != "", "an error")
        }
        spec.it("lists the notes as JSON") callback {
            body, _ = http.get("${base}/notes")
            spec.assert_str_eq(body, "[\"buy milk\"]", "the list")
        }
        spec.it("reports a missing actor on writes and reads") callback {
            actors.kill(app.notes)
            wait_for_idle()
            _, write_err = http.post("${base}/notes", "call home", "text/plain")
            _, read_err = http.get("${base}/notes")
            spec.assert_str_eq(write_err, "HTTP 503 Service Unavailable", "write")
            spec.assert_str_eq(read_err, "HTTP 503 Service Unavailable", "read")
        }
    }
    result = spec.run_summary(fw)
    http.server_stop(server)
    return result
}
```

```output
the notes service
    ✓ adds a note
    ✓ refuses an empty note
    ✓ lists the notes as JSON
    ✓ reports a missing actor on writes and reads

  4 passing
```

Run `ae test` to check every `*_test.ae` under `tests/`. It reports one
passing file for the four cases above. To check the test itself, remove the empty-note check in
`tests/main_test.ae`, run the tests again and restore the check.

Before extending the service, move the actor, messages and handlers to
`lib/notes/module.ae` and import `notes` from both programs so the tests
exercise the same code you ship. Use qualified names such as
`heap.new(notes.App)` and `spawn(notes.Notes())`. See [testing](testing.md).

The actor holds the notes in memory. A new instance starts empty.
The next step shows how to restrict file access. A durable service also
needs to save and restore the notes and decide when to acknowledge a
write. If clients retry writes after a timeout, give each request an ID
so the service can recognize a duplicate.

## 5. A sandbox for what it writes

To keep the notes, the service writes them to `data/notes.json`. The write
runs under a sandbox that grants writes under `data/` and nothing else, so
a path built wrongly (here, on purpose) is refused instead of writing
somewhere it should not:

```aether,run
import std.fs
import std.sandbox

// Writes the notes into data_dir and nowhere else. The stray write is
// the kind of bug a sandbox exists for: a path built from the wrong parts.
save_notes(data_dir: string, body: string) {
    saver = sandbox.new("saver") {
        grant_fs_write("${data_dir}/*")
    }
    defer sandbox.free(saver)

    sandbox.enforce(saver) callback {
        err = fs.write(fs.join_clean(data_dir, "notes.json"), body)
        println("data/notes.json: ${if err == "" { "written" } else { "refused" }}")
        stray = fs.write(fs.join_clean(data_dir, "../notes.json"), body)
        println("../notes.json: ${if stray == "" { "written" } else { "refused" }}")
    }
}

main() {
    root, err = fs.make_temp_dir("", "notes-")
    if err != "" {
        println("no temp dir: ${err}")
        exit(1)
    }
    defer fs.remove_tree(root)
    data = fs.join_clean(root, "data")
    fs.mkdir_p(data)

    save_notes(data, "[\"buy milk\"]")
    text, _ = fs.read(fs.join_clean(data, "notes.json"))
    println("saved: ${text}")
}
```

```output
data/notes.json: written
../notes.json: refused
saved: ["buy milk"]
```

The std calls check the grants on every platform. On Linux and FreeBSD,
`sandbox.spawn_socket` can also hold a whole child process to them at its
libc calls ([04-spawn-sandboxed](../examples/05-containment/04-spawn-sandboxed.ae),
[the containment sandbox](containment-sandbox.md)).

## 6. A release build

```bash
ae build                      # builds src/main.ae, optimised, into target/main
ae checksec target/main       # the hardening the binary carries
```

On Windows the binary is `target\main.exe`. `ae build` compiles at `-O2`,
with `-fstack-protector-strong` and `-D_FORTIFY_SOURCE=2`. `ae checksec`
reads what the binary has: position independence, a non-executable stack,
stack canaries, fortified libc calls and, on Linux, RELRO. A canary or a
fortified call appears only where a function has a buffer to protect, and
the prebuilt runtime is compiled without either (`make HARDEN=1` adds them
to a runtime built from source), so a small program can read "no" for
both. The binary runs without Aether installed: the runtime and the
standard library are linked into it.

## 7. Where next

- [HTTP server](http-server.md): TLS, HTTP/2, middleware, health probes,
  metrics, and the server's limits.
- [Actor concurrency](actor-concurrency.md): supervision, timeouts, and
  how the scheduler places actors.
- [Testing](testing.md): fluent assertions, test doubles, TAP and JUnit
  reports.
- [Config IS code](config-is-code.md): giving the service a typed,
  sandboxable configuration file written in Aether.
