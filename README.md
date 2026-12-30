# Aether Programming Language

[![CI](https://github.com/aether-lang-dev/aether/actions/workflows/ci.yml/badge.svg)](https://github.com/aether-lang-dev/aether/actions/workflows/ci.yml)
[![Windows](https://github.com/aether-lang-dev/aether/actions/workflows/windows.yml/badge.svg)](https://github.com/aether-lang-dev/aether/actions/workflows/windows.yml)
[![License](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
[![Website](https://img.shields.io/badge/website-aether--lang.dev-8A2BE2)](https://aether-lang.dev/)

Aether is a language for concurrent programs. Each actor owns its state and
handles one message at a time, so two HTTP requests can update the same
[collection of notes](docs/build-a-service.md#3-state-in-an-actor) without
writing a lock. Aether compiles to C and then to a native executable, with
no virtual machine or garbage collector.

You can also [restrict which files, networks and processes code can reach](docs/containment-sandbox.md).
The compiler checks permissions, and Linux and FreeBSD can enforce them
at the C library boundary too.

[Examples with recorded output](https://aether-lang.dev/repl.html) · [Install](#install) · [Build a service](docs/build-a-service.md) · [Benchmarks](#benchmarks) · [Tutorial](docs/tutorial.md)

## A first look

An actor is state that only messages reach. `spawn` starts one, `!` sends
to it without waiting, and the runtime spreads actors over every core:

```aether,run
message Greet {
    name: string
}

actor Greeter {
    state greeted = 0

    receive {
        Greet(name) -> {
            greeted = greeted + 1
            println("Hello, ${name}! (${greeted})")
        }
    }
}

main() {
    greeter = spawn(Greeter())
    greeter ! Greet { name: "Ada" }
    greeter ! Greet { name: "Grace" }
    wait_for_idle()
}
```

```output
Hello, Ada! (1)
Hello, Grace! (2)
```

Save the program as `hello.ae`. After [installing Aether](#install), run
`ae run hello.ae`. Add a third greeting before `wait_for_idle()` and run
it again. The same actor handles all three messages in order.

**What happens when a worker falls behind?** In the
[bounded mailbox example](examples/02-actors/14-bounded-mailbox.ae), an actor
sends itself five messages while it can hold only three. The fourth and
fifth calls to `try_send` report a full mailbox. With `!`, the runtime
counts two drops instead. Save the file as `worker.ae`, run `ae run worker.ae`,
then change `@mailbox(bound: 3)` to `@mailbox(bound: 5)` and run it again.

By default, pending messages can grow until memory runs out.
[The delivery rules](docs/actor-concurrency.md#the-delivery-contract)
explain when to set a bound. Next, see how a
[supervisor restarts a crashed worker](examples/02-actors/13-supervisor.ae)
or how an [HTTP handler waits for a confirmed write](docs/build-a-service.md#3-state-in-an-actor).

For a first contribution, try writing `spawn(Greeter)` in place of
`spawn(Greeter())`. [Issue #3923](https://github.com/aether-lang-dev/aether/issues/3923)
walks through improving the resulting diagnostic, from the parser to
the expected compiler output.

## Install

**Linux, macOS and FreeBSD:**

```bash
curl -sSL https://raw.githubusercontent.com/aether-lang-dev/aether/main/get.sh | sh
```

This installs the latest release into `~/.local` without sudo. The archive is checked against the release's SHA256SUMS before it is unpacked, and against its cosign signature too when cosign is installed ([release signing](docs/release-signing.md)). The script tells you if `~/.local/bin` is not on your `PATH`. Where no prebuilt binary exists for your platform it builds from source, which needs a C compiler and GNU make.

**Windows** (PowerShell). The first build can download GCC (about
250 MB, once, checked against a pinned SHA-256) if you don't have a
[C compiler configured](docs/getting-started.md#windows).

```powershell
$ProgressPreference = 'SilentlyContinue'
$rel = Invoke-RestMethod https://api.github.com/repos/aether-lang-dev/aether/releases/latest
$zip = ($rel.assets | Where-Object name -like '*-windows-x86_64.zip').name
$url = "https://github.com/aether-lang-dev/aether/releases/download/$($rel.tag_name)"
Invoke-WebRequest -UseBasicParsing "$url/$zip" -OutFile $zip
Invoke-WebRequest -UseBasicParsing "$url/SHA256SUMS" -OutFile SHA256SUMS
$want = ((Get-Content SHA256SUMS) -match " \*?$([regex]::Escape($zip))$" -split '\s+')[0]
if ((Get-FileHash $zip -Algorithm SHA256).Hash -ne $want) { throw "checksum mismatch for $zip" }
Expand-Archive $zip -DestinationPath "$env:LOCALAPPDATA\Programs\aether"
[Environment]::SetEnvironmentVariable('Path', "$env:LOCALAPPDATA\Programs\aether\bin;" + [Environment]::GetEnvironmentVariable('Path', 'User'), 'User')
```

Then open a new terminal.

[Getting Started](docs/getting-started.md#installation) has the other ways in: a release archive by hand, a clone with `./install.sh`, and building from source on each platform.

## Your first program

If you saved the [greeter](#a-first-look), run `ae run hello.ae` from
its directory. To start a project with a sample program and a test, run

```bash
ae init hello
cd hello
ae run
ae test
```

`ae init` writes a project (`aether.toml`, `src/main.ae`, a first test in `tests/main_test.ae`), `ae run` builds and runs it, and `ae test` runs the test. `ae run file.ae` runs a single file. `ae help` lists every command: `build`, `test`, `fmt`, `check`, `add` for packages, `repl`, and `upgrade` / `install` / `use` for versions ([the `ae` command](docs/getting-started.md#the-ae-command)).

For VS Code and Cursor, `editor/vscode/install.sh` adds syntax highlighting and a theme ([editor setup](docs/getting-started.md#editor-setup)).

## What it offers

- **Actors.** `actor`, `receive` and `!`, scheduled across cores by the runtime with lock-free mailboxes and work stealing; supervisors, links, monitors and bounded mailboxes for failure handling. See [Actor concurrency](docs/actor-concurrency.md).
- **Permissions in the source.** A library built with `--emit=lib` can reach no files, network or processes until the host grants them (`--with=fs,net,os`). `hide` and `seal except` keep outer names out of a block, a closure or an actor handler. On Linux and FreeBSD an `LD_PRELOAD` layer checks the C library calls themselves against the same grants. See [the containment sandbox](docs/containment-sandbox.md), which also lists what it does not stop.
- **Memory without a garbage collector.** Strings, closures and the structs, tuples and optionals built from them are reference counted by the compiler and released at a point the source shows; handles such as lists, maps and sockets are freed with `defer`. CI runs every combination of value kind, place and transfer (the ownership grid) on each pull request, looking for leaks, double frees and use after free. See [Memory management](docs/memory-management.md).
- **Checks you can see.** Indexing is bounds checked and functions can state `requires` and `ensures`. The compiler drops the checks it can prove, and `ae check --bce-lines` and `--contract-lines` list, by source line, what is left and why. A function marked `@checkfree` does not compile if a bounds check remains in it. See [bounds checks](docs/language-reference.md#bounds-checks-by-source-line) and [contract folding](docs/contract-folding.md).
- **Configuration as code.** A library's API can double as its configuration language through trailing blocks, so an operator's configuration is an Aether program, type-checked and compiled like any other. See [Config IS code](docs/config-is-code.md).
- **C both ways.** Call C through `extern` and link existing libraries; build an Aether library that C, Python, Java or Ruby can load. See [C interop](docs/c-interop.md) and [`--emit=lib`](docs/emit-lib.md).
- **Other languages inside.** [aether-guest-languages](https://github.com/aether-lang-dev/aether-guest-languages) runs Lua, Python, Perl, Ruby, Tcl, JavaScript, Go, Java and others from an Aether program, under the same grant list.
- **A standard library for services.** HTTP server and client with TLS, HTTP/2, WebSocket and SSE, a reverse proxy, JSON, files, processes, logging and cryptography. See [the standard library reference](docs/stdlib-reference.md).
- **One tool.** `ae` builds, runs, tests, formats and fetches packages, and cross-compiles with `ae build --target`. Linux, macOS, Windows, FreeBSD, WebAssembly and embedded targets. See [Getting Started](docs/getting-started.md).

There are no classes and no inheritance: structs are plain data, behaviour lives in functions and closures, and the actor is the one unit of encapsulated state ([paradigm placement](docs/language-reference.md#paradigm-placement)).

## Benchmarks

In the [2 December 2026 run](docs/performance-benchmarks.md#results) on
four Linux vCPUs, Aether's largest advantage over Go was passing one
message back and forth. When eight workers shared the work, their
throughput ranges overlapped and Go did more work per CPU-second.

| Workload | Aether | Go |
| --- | ---: | ---: |
| Ping-pong, million round trips/s | 16.44 | 3.47 |
| Fork-join, million messages/s | 20.19 | 19.04 |
| Fork-join, million messages per CPU-second | 5.08 | 8.06 |

These medians measure in-memory message passing on one machine. The
[full results](docs/performance-benchmarks.md) cover five patterns in
eleven languages, with ranges, memory use and [queue policies](docs/performance-benchmarks.md#reading-the-results).
The [suite](benchmarks/cross-language/) groups scheduled runtimes and
thread-and-queue implementations separately [because they do different work](benchmarks/cross-language/FAIRNESS.md#two-tiers).

To run just these two comparisons from a clone with the
[required tools](benchmarks/cross-language/config.md), use a POSIX shell.

```bash
BENCH_LANGS=aether,go BENCH_PATTERNS=ping_pong,fork_join BENCH_STRICT=1 make benchmark-results
```

Read the JSON files in `benchmarks/cross-language/visualize/`, or run
`make benchmark` for the [full suite and results page](docs/performance-benchmarks.md#running-the-suite).

`make bench-core` measures Aether on its own: strings, maps, JSON, the compiler, and sixteen programs that push, scan and walk large slices ([benchmarks](benchmarks/README.md)). Functions that call themselves get a private C body, which makes the recursive ones of those sixteen up to 1.96x faster ([recursive functions](docs/language-reference.md#recursive-functions)).

## Learn

In this order:

1. [Getting Started](docs/getting-started.md): install, a first program, a project, the tools.
2. [The path through the examples](examples/README.md): one idea per file, from the first program to actors, the standard library, C, the sandbox and whole programs. CI builds every one and checks the output of each that runs unattended.
3. [The tutorial](docs/tutorial.md): the same path in prose, with common mistakes and exercises.
4. [Build a service](docs/build-a-service.md): one program from an empty directory to a tested, sandboxed release build.

Alongside them: [Coming from Go, Rust or Erlang](docs/coming-from-go-rust-erlang.md), the [glossary](docs/glossary.md), the [language reference](docs/language-reference.md), and [Rosetta Code tasks](examples/README.md#8-rosetta-code) solved in Aether. [The documentation map](docs/README.md) lists every guide by what it is for.

## Status

Aether is before 1.0. Real programs are built in it every day: the sibling projects below, ports such as [MicroQuickJS](https://github.com/aether-lang-dev/mquickjs-ae) and [zsync](https://github.com/aether-lang-dev/zsync-port), and [avn](https://github.com/aether-lang-dev/avn), a reimplementation of Subversion.

- **Releases.** Each merge to `main` goes into the next release (`0.x.0`), and releases come out one to four times a day. Before upgrading, record `ae version` and read the [changelog](CHANGELOG.md). To [return to a release](docs/getting-started.md#version-management), install it with `ae install <version>` if needed, select it with `ae use <version>`, then check `ae version`.
- **What can change.** The language can still change before 1.0. A change that makes the compiler refuse a program it used to accept says so in the changelog, and its error message names the form to write instead. Each `aether_<name>` export of an `--emit=lib` library keeps its name across releases.
- **What CI holds on every pull request:**
  - builds on Linux (GCC, Clang, and a hardened build), macOS (ARM64 and x86_64), Windows and FreeBSD;
  - the whole test suite, and every example and documentation program;
  - the ownership grid, which catches leaks and double frees for every kind of value;
  - AddressSanitizer, Valgrind and UBSan over the C unit tests;
  - when the change reaches the code they check: AddressSanitizer and UBSan over the `.ae` programs (ASan leaves out a listed few that its own instrumentation would defeat, each with its reason), ThreadSanitizer and the fuzzers.
- **Where the work is.** [Issues](https://github.com/aether-lang-dev/aether/issues) is the roadmap. Each change is a pull request that closes its issues, with a test that failed before it.

## Contributing

- [CONTRIBUTING.md](CONTRIBUTING.md#your-first-contribution) goes from a fresh clone to an opened pull request, says how changes are judged, and maps the source tree.
- [`good first issue`](https://github.com/aether-lang-dev/aether/issues?q=is%3Aissue+is%3Aopen+label%3A%22good+first+issue%22) lists tasks that need no deep knowledge of the compiler, each with the files to read and how to test it.
- [Discussions](https://github.com/aether-lang-dev/aether/discussions) is the place for questions, ideas and what you built.
- [Architecture](docs/architecture.md) and [a tour of the compiler](docs/compiler-tour.md) explain how the compiler and runtime fit together.

The areas with the most to do are the standard library, the tools (`ae`, the language server, the formatter), the documentation and examples, and the runtime's performance.

## Sibling projects

These live in their own repositories, release on their own, and use Aether the way any outside project does (`import` against an install, `$(ae cflags)` for the link line), so they double as references for building on it:

- **[aether-ui](https://github.com/aether-lang-dev/aether-ui)**: a cross-platform widget toolkit (GTK4 on Linux, AppKit on macOS, Win32 on Windows), with a test server for driving an app headless. [sae](#sibling-sae), below, draws its pages with it.
  - **[OpenDisk-ae](https://github.com/aether-lang-dev/OpenDisk-ae)** is an unofficial port of OpenDisk, a macOS SwiftUI disk-usage app, to Aether UI: one codebase on Linux, macOS and Windows, with a rings chart of where the space went, search across every scanned name, and a Collector for deleting files together.
  - **[Grove](https://github.com/aether-lang-dev/grove-filemanager)** is a file explorer for Linux, macOS and Windows: tabs and two panes, several ways to look at a folder (a gallery and a disk map among them), search, a queue of copies and moves that can be paused and undone, a trash, and tools such as rename-many, folder sync and duplicate finding.
  - **[slint-ports](https://github.com/paul-hammant/slint-ports)** are unofficial ports of two Rust and Slint desktop apps to Aether UI, by hand, with nothing of the Rust, the Slint or the studio engine's C++ left: Device DAW, a digital audio workstation on `std.audio` and `contrib.midi`, and Concat, a video editor on `contrib.avcodec`. Each pane is a function of the app's state, so the tests press every one with no window open.
  - **[Schevana in Aether](https://github.com/paul-hammant/Schevana)** is an unofficial port of Pavel Uvarov's Lisp Machine-style desktop from Chez Scheme to Aether UI: overlapping windows, seventeen apps, seventeen looks and a REPL that acts on it all. About half was written by a Scheme program that reads the original's libraries and writes Aether, and what the two compute and draw is compared line by line.
- **[aeb](https://github.com/aether-lang-dev/aeb)**: a build system for polyglot monorepos. Each module has a small build file in Aether; aeb builds independent modules in parallel and skips work whose inputs have not changed. These four use it to build one Aether core into a shared library, with a thin binding per language around it, in one run:
  - **[Selaenium](https://github.com/aether-lang-dev/selaenium)** is an unofficial fork of the Selenium team's WebDriver core, ported to Aether, with bindings for 28 languages.
  - **[Servirtium VCR](https://github.com/servirtium/servirtium-vcr)** records and replays the HTTP conversations your tests have with other services, like Postman's mock servers but kept as Markdown files in your own version control rather than in an online service, with bindings for 30 languages.
  - **[HtmlSanitizer](https://github.com/paul-hammant/html-sanitizer)** is an unofficial fork of Michael Ganss's C# HTML sanitizer, ported to Aether, with bindings for 21 languages and a WebAssembly build for the browser, so XSS cleaning is identical in all of them.
  - **[libphonenumber-ae](https://github.com/aether-lang-dev/libphonenumber-ae/tree/reboot)** is an unofficial fork of Google's libphonenumber with one core, compiled from Google's own metadata, in place of a reimplementation per language, with bindings for 20 languages.
- **[aeo](https://github.com/aether-lang-dev/aeo)**: an infrastructure orchestrator. One Aether composition brings up a tree of containers, jails and VMs in dependency order, confines them and tears them down in reverse. The same composition runs on Linux (podman, Docker, LXC, KVM), FreeBSD (jails, bhyve), macOS (Docker Desktop) and Windows (podman in WSL, or wslc).
- <a id="sibling-sae"></a>**[sae](https://github.com/aether-lang-dev/sae-it-aint-so)**: a browser whose pages are small TypeScript programs, each run on QuickJS with memory and time limits and a grant list. [Spraedsheet](https://github.com/aether-lang-dev/spraedsheet) is a spreadsheet built on it.
- **[ae3d](https://github.com/aether-lang-dev/ae3d)**: a 3D engine for open worlds full of people: crowds, animated characters, physics and a Vulkan renderer, with shaders written in Aether.
  - **[Voxael](https://github.com/paul-hammant/voxael/tree/port/aether-voxel)** is an isometric sandbox ported from Quickshell/QML to Aether. It uses Aether UI and ae3d's CPU renderer.
  - **[Low Water](https://github.com/paul-hammant/low-wataer/tree/aether-fork/ae)** is Anthony Green's first-person shooter, ported from Common Lisp to Aether. ae3d draws its sectors with Vulkan or OpenGL, and Aether UI gives the window, menus and HUD, so AetherUIDriver can play it the way a player sees it.
  - **[Amberwick Farm](https://github.com/paul-hammant/amberwick-farm-game)** is a port of Code Bear's three.js farm game to ae3d.
  - **[Prop Flight](https://github.com/paul-hammant/flightsim-ported-to-aether)** is Harry Herbig's three.js flight simulator, ported to ae3d, on Vulkan or OpenGL.
  - **[Rally Simulator](https://github.com/aether-lang-dev/rally-simulator)** is Plotwide's three.js forest rally stage, ported to ae3d: rain, puddles and a 240 Hz car simulation on aephysics in one native process, whose trace matches the browser original's to within 0.00001 over 150 seconds of driving.
  - **[21 Qwen4 games](https://github.com/paul-hammant/21-games-ported-to-aether)** are Code Bear's 21 three.js browser games, each ported to ae3d as a native program sharing one kit of modules.

A change that is not a compiler, runtime or standard library concern may belong in one of them.

## Supporting Aether

Aether is free and open source, built and maintained in personal time. CI runners, cross-platform testing infrastructure, and future project hosting cost real money.

If Aether is useful to you, consider [sponsoring the project on GitHub](https://github.com/sponsors/nicolas-maman). Every contribution goes directly into development and infrastructure.

[![Sponsor](https://img.shields.io/badge/Sponsor-Aether-blue?logo=github-sponsors)](https://github.com/sponsors/nicolas-maman)

## Acknowledgments

Aether's main lineage is:

- **Erlang/OTP**, actor model, message passing, receive-pattern syntax, and
  "let it be isolated behind a mailbox" concurrency.
- **Go**, pragmatic tooling, simple syntax, explicit `(value, err)` returns,
  and stdlib surfaces that favor direct operational code over framework magic.
- **Rust**, systems-programming discipline, explicit capability boundaries,
  zero-cost lowering goals, and careful ownership/lifetime thinking without
  adopting a borrow checker.
- **Pony**, actor-oriented type-safety ideas and the object-capability framing
  behind sandboxed imports, lexical `hide` / `seal`, and explicit grants.
- **Smalltalk / Ruby / Groovy**, block and closure ergonomics: trailing-block
  builders, `do |x| ... end`-style readability, and DSL-shaped APIs where the
  closure is the configuration.

Smaller facets are deliberately borrowed or adapted from elsewhere:

- **Elixir / Erlang lists**, for `*StringSeq`: O(1) head/tail/cons/length,
  structural sharing, and pattern matching with `[h | t]`.
- **Odin**, for struct field injection via `using embed: Sub` while omitting
  Odin's broader `using` statement form.
- **Nim / Pony**, for nominal wrapper and move-only-style ideas in features
  such as distinct types and isolated actor-message payloads.
- **V**, for compact systems-language ergonomics and some C-adjacent syntax
  choices in declarations, modules, and direct standard-library APIs.
- **Ruby**, for heredoc dedent rules in the `<<MARKER ... MARKER` syntax.
- **Go's standard library**, for concrete API semantics such as
  `filepath.Clean` / `filepath.Rel`-style path helpers and proxy environment
  handling compatible with `HTTP_PROXY`, `HTTPS_PROXY`, and `NO_PROXY`.
- **Java, gVisor, WASI, Deno, and FreeBSD Capsicum**, as comparison points and
  partial prior art for sandboxing, syscall boundaries, and capability-style
  containment.
- **HCL, Helm, Pulumi, CDK, and YAML ecosystems**, as the configuration systems
  Aether's trailing-block "config is code" style is intentionally designed to
  replace for programmable server-shaped libraries.
- **Rust macros, jOOQ, and RSpec**, as reference points for what Aether's
  trailing-block DSLs can express directly without a macro or code-generation
  layer.

## License

MIT License. See [LICENSE](LICENSE) for details.
