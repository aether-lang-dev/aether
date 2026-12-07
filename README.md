# Aether Programming Language

[![CI](https://github.com/aether-lang-dev/aether/actions/workflows/ci.yml/badge.svg)](https://github.com/aether-lang-dev/aether/actions/workflows/ci.yml)
[![Windows](https://github.com/aether-lang-dev/aether/actions/workflows/windows.yml/badge.svg)](https://github.com/aether-lang-dev/aether/actions/workflows/windows.yml)
[![License](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
[![Platform](https://img.shields.io/badge/platform-Windows%20%7C%20Linux%20%7C%20macOS%20%7C%20WASM%20%7C%20Embedded-lightgrey)]()
[![Website](https://img.shields.io/badge/website-aether--lang.dev-8A2BE2)](https://aether-lang.dev/)

A compiled actor language whose permissions are part of the source, enforced from compile time down to libc (the libc layer on Linux/FreeBSD; Windows gets the compile-time and scope layers). No VM and no garbage collector: the compiler emits readable C.

**Website: [aether-lang.dev](https://aether-lang.dev/)** · **Try it in the browser: [the REPL](https://aether-lang.dev/repl.html)** · **Learn: [the tutorial](docs/tutorial.md)**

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

`ae run hello.ae` compiles that to C, then to a native program, and runs
it. The strings are reference counted by the compiler, so there is no
`free` to write and no garbage collector. [The path through the
examples](examples/README.md) goes on from here one idea per file.

## Overview

Most languages treat "what may this program touch?" as a deployment problem. Aether makes it a language problem: code runs against an explicit grant list, enforced three times over. At compile time, `--emit=lib` starts capability-empty and the host opts modules in with `--with=fs,net,os`. At scope level, `hide` and `seal except` stop ambient names from leaking into any lexical block, a closure, a trailing-block DSL, an actor handler. At runtime, an `LD_PRELOAD` shim checks libc itself (`open*`, `connect`/`bind`, `execve`, `mmap`, `dlopen`, `getenv`) against the same grants, inherited across `execve`. This third layer is Linux/FreeBSD only (there is no `LD_PRELOAD` on Windows). See [Containment Sandbox](docs/containment-sandbox.md) for the threat model, the prior art it draws on, and the known bypass surface.

Concurrency is actor-shaped: `actor`, `receive` and `!`, with automatic multi-core scheduling, lock-free mailboxes, and migration that converges chatty actors onto one core. The compiler emits readable C, not bytecode and not a VM, which is an implementation choice rather than the pitch: it buys native speed, direct linking against existing C libraries, and a runtime that ports anywhere a C toolchain reaches.

**Where it sits on the OO / FP spectrum:** structs are plain data, behaviour lives in free functions, and closures and trailing blocks are first-class, so the language leans closer to functional than object-oriented. There are no classes, no inheritance and no method dispatch; the one piece of OO machinery present is the actor, which is stateful and encapsulated behind a message boundary but has no polymorphism. See [Language Reference § Paradigm placement](docs/language-reference.md#paradigm-placement).

The load-bearing features:

- **Actor concurrency**, scheduled across cores by the runtime: lock-free messaging, locality-aware spawning, work stealing. See [Actor Concurrency](docs/actor-concurrency.md).
- **Config IS code**: a library's API doubles as its configuration language through trailing-block closures, so an operator's config is an ordinary Aether program. It is compiled to native code and type-checked like any other, and it is the whole Turing-complete language: functions, loops, conditionals and the standard library are simply there. It is not YAML parsed at startup with variables and allusions to conditionals bolted on, and nothing in it is interpreted. A misspelt setting or a value of the wrong type is a compile error, and the sandbox (`--with=`, `hide`, `seal except`) bounds what an untrusted one can reach. See [Config IS Code](docs/config-is-code.md).
- **Polyglot host, both directions**: run Lua / Python / Perl / Ruby / Tcl / JS / Go / Java and more under the same grant list through [aether-guest-languages](https://github.com/aether-lang-dev/aether-guest-languages), or embed Aether into Python, Java, and Ruby through `--emit=lib` typed SDKs with per-guest memory and deadline caps. See [Embedding & emit=lib](docs/emit-lib.md).
- **Networking in the stdlib**: an HTTP server with TLS, HTTP/2, WebSocket, SSE, and zero-copy `sendfile(2)`, plus a reverse proxy with load balancing, health checks, caching and a circuit breaker. See [HTTP Server](docs/http-server.md) and [Reverse Proxy](docs/http-reverse-proxy.md).
- **Deterministic memory, no garbage collector**: strings, closures and the structs, tuples and optionals built from them are reference counted by the compiler and released at a point the source shows; containers and C resources are freed with `defer`. Each meaningful combination of value kind, place and transfer is a cell of the ownership grid, which CI runs on every pull request to catch leaks, double frees and use after free. See [Memory Management](docs/memory-management.md).
- **Ergonomics**: type inference, `(value, err)` multi-value returns, optionals and sum types checked at compile time, named and default arguments, `requires`/`ensures` contracts, `@derive(eq)` and `@derive(schema)`, and a single `ae` command for build, run, test, fmt and packages. See [Language Reference](docs/language-reference.md).
- **Portability as a feature**: Linux, macOS, Windows, FreeBSD, WebAssembly, and embedded targets; cross-compile with `ae build --target=<triple>`. See [Architecture](docs/architecture.md).

## Benchmarks

Aether is fastest where actors hand messages to each other. [benchmarks/cross-language](benchmarks/cross-language/) runs five actor benchmarks, four from the [Savina suite](https://dl.acm.org/doi/10.1145/2687357.2687368) plus [skynet](https://github.com/atemerev/skynet), in eleven languages, each written with that language's own concurrency tools. In the latest full run (2 December 2026):

- Ping-pong and thread ring, one message passed from actor to actor: Aether was the fastest of the eleven, twice C++ and Rust on ping-pong and 3 to 5 times Go on both.
- Counting, a stream of messages into one actor: twice Go's rate, behind only C++.
- Fork-join and skynet, spreading work over many actors and gathering it: level with Go and Pony; C and C++ are ahead on fork-join.

Every language's results, the method and the fairness rules are in [Performance benchmarks](docs/performance-benchmarks.md) and [FAIRNESS.md](benchmarks/cross-language/FAIRNESS.md).

```bash
make benchmark    # builds every language, runs the suite, serves the results at http://localhost:8080
```

## Quick Start

### Install

**Linux / macOS / FreeBSD, prebuilt binary (no toolchain, no build):**

Every [release](https://github.com/aether-lang-dev/aether/releases/latest) ships a ready-to-run tarball (`ae` + `aetherc` + stdlib) named `aether-<version>-<platform>.tar.gz`, where `<platform>` is one of `linux-x86_64`, `macos-arm64`, `macos-x86_64`, `freebsd-x86_64`, `android-aarch64`. Set your platform; the first line reads the latest version from GitHub:

```bash
VER=$(curl -fsSI https://github.com/aether-lang-dev/aether/releases/latest | sed -n 's#^[Ll]ocation: .*/tag/v\([^[:space:]]*\).*#\1#p')
PLATFORM=linux-x86_64        # or macos-arm64, macos-x86_64, freebsd-x86_64, android-aarch64
mkdir -p ~/.local/aether
curl -fsSL "https://github.com/aether-lang-dev/aether/releases/download/v${VER}/aether-${VER}-${PLATFORM}.tar.gz" | tar xz -C ~/.local/aether
export PATH="$HOME/.local/aether/bin:$PATH"     # add to ~/.bashrc / ~/.zshrc to persist
ae version
```

**Linux / macOS, remote one-liner (no clone):**

```bash
curl -sSL https://raw.githubusercontent.com/aether-lang-dev/aether/main/get.sh | sh
```

Installs the latest release's prebuilt binary, verified against its SHA256SUMS (and its cosign signature where cosign is installed), into `~/.local` (sudo-free). Where no prebuilt exists for the platform, or with `AETHER_FROM_SOURCE=1`, it builds from source instead; Aether compiles to C, so that needs only a C compiler and GNU make. Pin a version with `AETHER_REF=<tag>` (see the [releases page](https://github.com/aether-lang-dev/aether/releases) for tags), or change the prefix with `PREFIX=/usr/local` (system-wide; needs sudo). Add `~/.local/bin` to your `PATH` if it isn't already.

**Linux / macOS, full clone install** (editor extension, `ae version` management, shell-PATH setup, `~/.aether` layout):

```bash
git clone https://github.com/aether-lang-dev/aether.git
cd aether
./install.sh
```

Installs to `~/.aether` and adds `ae` to your PATH. On NetBSD and OpenBSD, see [Building on NetBSD / OpenBSD](docs/bootstrap-from-source.md#building-on-netbsd--openbsd) for the packages and `gmake CC=cc`. Restart your terminal or run `source ~/.bashrc`, `~/.zshrc`, or `~/.bash_profile`. Add `--contrib-too` (`./install.sh --contrib-too`) to also build and install the native contrib modules (sqlite, avcodec, …) whose dev libraries your machine has.

**Windows, download and run:**

1. Download `aether-*-windows-x86_64.zip` from [Releases](https://github.com/aether-lang-dev/aether/releases)
2. Extract to any folder (e.g. `C:\aether`)
3. Add `C:\aether\bin` to your PATH
4. **Restart your terminal** (so PATH takes effect)
5. Run `ae init hello && cd hello && ae run`

GCC is downloaded automatically the first time you run a program (~80 MB, one-time), no MSYS2 or manual toolchain setup required.

**All platforms:** `ae upgrade` installs the latest release and switches to it, `ae install <tag>` and `ae use <tag>` pin one, `ae version list` lists them ([version management](docs/getting-started.md#version-management)).

### Your first program

`ae init hello && cd hello && ae run` makes a project and runs it; `ae run file.ae` runs one file, such as `examples/01-language/01-hello.ae`.

To build without installing, `make ae` builds `build/ae`; [CONTRIBUTING](CONTRIBUTING.md#your-first-contribution) goes from there.

### Editor Setup (Optional)

`cd editor/vscode && ./install.sh` adds syntax highlighting, file icons and a dark theme to VS Code and Cursor ([details](docs/getting-started.md#editor-setup)).

### The `ae` command

`ae` is the single entry point, like `go` or `cargo`: `ae init`, `ae run`, `ae build`, `ae test`, `ae fmt`, `ae check`, `ae add` for packages, `ae repl`, and `ae install` / `ae upgrade` / `ae use` for versions. `ae help` lists every command and `ae <command> --help` its options; [Getting Started](docs/getting-started.md#the-ae-command) has the full list and the `make` targets.

**Building from source on Windows** uses the MSYS2 MinGW 64-bit shell and GNU make; [Getting Started](docs/getting-started.md#building-from-source-on-windows) has the steps, and how HTTPS finds its certificates on Windows.

## Project Structure

```
aether/
├── compiler/            # aetherc: Aether source to C
│   ├── parser/          #   lexer and parser, source to AST
│   ├── aether_module.c  #   imports: finds modules, merges them into one program
│   ├── analysis/        #   type checker, inference, effect and purity checks
│   ├── codegen/         #   C generation for expressions, statements, actors
│   └── aetherc.c        #   the compiler's entry point
├── runtime/             # what every program links
│   ├── actors/          #   actors and lock-free mailboxes
│   ├── scheduler/       #   multi-core work-stealing scheduler, cooperative backend
│   ├── memory/          #   arenas, pools, batch allocation
│   ├── sandbox/         #   kernel sandbox layers, audit, sandboxed spawn
│   └── config/ utils/   #   platform detection, CPU features, threads
├── std/                 # the standard library: one directory per module
│                        #   (module.ae, its C, README.md, tests), e.g.
│                        #   string, collections, json, http, tcp, fs, os,
│                        #   cryptography, regex, sandbox, spec (tests)
├── contrib/             # optional modules outside std: sqlite, quickjs,
│                        #   jq, vulkan, d3d12, metal, templating, ...
├── tools/               # ae (ae.c, ae_*.c), the formatter, cache, bindgen, REPL
├── lsp/                 # the language server
├── editor/vscode/       # syntax highlighting and theme
├── examples/            # the learning path, 01-language to 08-rosetta,
│                        #   each built and checked by CI
├── tests/               # regression/, integration/, syntax/, compiler/,
│                        #   runtime/, ownership_grid/, fuzz/, ...
├── benchmarks/          # cross-language suite, core (make bench-core), ownership
├── docs/                # guides, reference, design notes
└── docker/              # images for CI, WASM and embedded builds
```

## Closures and Builder DSL

A block after a function call takes one of three shapes. They look alike but differ in semantics, and the choice is how a program separates DSL structure from runtime behaviour.

| Mode | Syntax | Semantics |
|------|--------|-----------|
| **Immediate** | `func() { block }` | Runs inline at the call site, used for DSL structure |
| **Closure** | `func() \|x\| { block }` | Real closure with explicit params, hoisted to a C function |
| **Callback** | `func() callback { block }` | Real closure that captures enclosing scope, no params needed |

```aether,fragment
// Immediate, declarative structure, runs during construction
panel("Settings") {
    button("OK")
    button("Cancel")
}

// Closure, explicit params, deferred invocation
apply_twice(x: int, f: fn) { return call(f, call(f, x)) }
doubler = |x: int| -> x * 2
println(apply_twice(3, doubler))    // 12

// Callback, captures from scope, runs when invoked
counter = ref(0)
btn("increment") callback { ref_set(counter, ref_get(counter) + 1) }
btn("decrement") callback { ref_set(counter, ref_get(counter) - 1) }
```

The compiler distinguishes them at parse time, which is what the sandboxing above relies on: `hide`/`seal except` checks run against the hoisted form of `closure` and `callback` blocks, so a `seal except req, res` on a callback body keeps the body from reaching the outer scope. Immediate blocks inherit the caller's lexical scope by design: they are structure, not callbacks.

Inspired by Smalltalk blocks, Ruby's blocks/procs, Groovy closures, and Kotlin/SwiftUI's trailing-block DSLs. See [Closures and Builder DSL](docs/closures-and-builder-dsl.md) for the builder-context mechanism, ref cells, and full DSL pattern; see [Closure lineage and runtime tradeoffs](docs/design/closure-lineage-and-runtime-tradeoffs.md) for why Aether keeps closure-shaped values without adopting a Lisp/Smalltalk runtime.

## Config IS Code

**Don't ship a YAML loader.** If your Aether library has a "start the thing" surface, HTTP server, daemon, agent, scheduler, test rig, expose it as a closure-DSL block and let the operator's "config" be a `.ae` file they run with `ae run`. The pattern collapses YAML → templating → second-language-DSL (HCL, Helm) → embedded-scripting all into one thing: real Aether, compiled to native code and type-checked before it runs, sandboxable, with the full language and stdlib available when the operator needs them. Nothing is parsed or interpreted at startup.

```aether,fragment
import avnserver

main() {
    avnserver.serve {
        host("127.0.0.1")
        port(9990)
        superuser_token(env("SUPER_TOKEN"))   // computed at config time
        repo("alpha", "/srv/alpha")
        repo("beta",  "/srv/beta")
    }
}
```

Same file is config, validation, conditional logic, and the entry point. No second parser, no second type system, no template language. Sandboxing (`--emit=lib --with=...`, `hide`, `seal except`) keeps it safe to accept untrusted configs as the embedded-DSL case demands. See [Config IS Code](docs/config-is-code.md) for the full progression (YAML → HCL → Pulumi → here) and library-author recipe.

## Documentation

[The documentation map](docs/README.md) lists every guide, reference and
design note by what it is for.

**Learn Aether**, in this order:

- [Getting Started](docs/getting-started.md) - Install, a first program, a project, the tools
- [The path through the examples](examples/README.md) - One idea per file, from the first program to actors, std, C, the sandbox and whole programs; CI builds every one and checks the output of each that runs unattended
- [The tutorial](docs/tutorial.md) - The path told in prose, a chapter per part, each with programs CI runs, common mistakes and exercises, and a syntax quick reference
- [Rosetta Code tasks](examples/README.md#8-rosetta-code) - 25 classic tasks (FizzBuzz, N-queens, Roman numerals, Levenshtein distance, ...) as whole Aether programs CI runs, each linked to its Rosetta Code page and counted in lines beside Go and Python
- [Build a service](docs/build-a-service.md) - One program from an empty directory to a tested, sandboxed release build
- [Coming from Go, Rust or Erlang](docs/coming-from-go-rust-erlang.md) - What carries over, and what does not
- [Glossary](docs/glossary.md) - The words the others use, defined
- [Language Reference](docs/language-reference.md) - Complete language specification

**Reference and guides:** [the documentation map](docs/README.md) lists every guide by what it is for. The ones most reached for: the [standard library reference](docs/stdlib-reference.md), the [HTTP server](docs/http-server.md), [C interop](docs/c-interop.md), [memory management](docs/memory-management.md), [testing](docs/testing.md) and the [containment sandbox](docs/containment-sandbox.md).

## Development

[CONTRIBUTING.md](CONTRIBUTING.md#your-first-contribution) has the build, the tests, the checks CI runs and what each platform needs; `make help` lists every target. `make benchmark` runs the [cross-language benchmarks](benchmarks/cross-language/README.md) and serves their results at http://localhost:8080.

## Sibling Projects

The Aether ecosystem includes downstream consumers that live in their
own repos and release independently:

- **[aether-ui](https://github.com/aether-lang-dev/aether-ui)**,
  Cross-platform widget toolkit (GTK4 on Linux, AppKit on macOS, Win32
  on Windows) with an AetherUIDriver HTTP test server for headless
  integration testing. Previously shipped as `contrib/aether_ui/` in
  this repo; spun out so it can iterate on its own cadence.
- **[aeb](https://github.com/aether-lang-dev/aeb)**, a build system for
  polyglot monorepos, written in Aether. Each module carries a small
  dot-prefixed build file (`.build.ae`, `.tests.ae`) in Aether's closure
  DSL. aeb reads a dependency graph from their `dep(...)` lines, builds
  independent modules in parallel, and skips work whose inputs haven't
  changed. It has SDKs for Aether and more than 30 other languages:
  Java/Maven, Rust, Go, TypeScript, .NET and more. A little like Bazel:
  the graph lives in small per-module files you can grep, but aeb uses
  the compilers already on your PATH rather than fetching pinned ones.
- **[aeo](https://github.com/aether-lang-dev/aeo)**, an infrastructure
  orchestrator, written in Aether. One composition in Aether's closure
  DSL brings up a tree of containers, jails and VMs in dependency
  order, waits for each to be healthy, confines them, and tears them
  down in reverse. Think Docker Compose across containers, jails and
  VMs, with the composition as a program (as in Pulumi) rather than
  YAML.
- **[sae](https://github.com/aether-lang-dev/sae-it-aint-so)**, a
  browser whose pages are small TypeScript programs rather than HTML.
  Each runs on QuickJS in its own runtime, with memory and time limits
  and a grant list, and draws native aether-ui widgets or vector
  graphics. [RexxSheet](https://github.com/RexxJS/example-app-spreadsheet)
  is a spreadsheet built as a sae app, with Excel and REXX formulas;
  every action in it is a command that a REXX script, or an AI client
  over MCP, can drive.
- **[ae3d](https://github.com/aether-lang-dev/ae3d)**, a 3D game engine
  for open worlds full of people, written in Aether: crowds, animated
  characters, physics and a Vulkan renderer. Its shaders and compute
  kernels are Aether `quote`s, and a kernel's same source also runs
  natively on the CPU. Programs and agents can drive it over a control
  channel and check the frames it draws.

If you're adding to Aether and the change isn't a runtime / compiler /
stdlib concern, the right home may be one of the siblings above. These
repos consume Aether the same way external users do, `import` against
the installed `share/aether/` tree plus `$(ae cflags)` for the link
line, so they're useful references for downstream integration shapes.

## Status

Aether is before 1.0. Real programs are built in it every day:

- the sibling repositories above;
- ports of C and Go programs: [MicroQuickJS](https://github.com/aether-lang-dev/mquickjs-ae), [zsync](https://github.com/aether-lang-dev/zsync-port) and Subversion;
- a [3D engine and scene editor](https://github.com/aether-lang-dev/ae3d).

What that means for you:

- **Releases.** Every merge to `main` that passes CI becomes a release (`0.x.0`), usually one to four a day. Each release lists its changes in [CHANGELOG.md](CHANGELOG.md), and `ae install <version>` pins one.
- **What can change.** The language can still change before 1.0. A change that makes the compiler refuse a program it used to accept says so in the changelog, and its error message names the form to write instead. Each `aether_<name>` export of an `--emit=lib` library keeps its name across releases.
- **What CI holds on every pull request:**
  - builds on Linux (GCC, Clang, and a hardened build), macOS (ARM64 and x86_64), Windows and FreeBSD;
  - the whole test suite, and every example and documentation program;
  - the ownership grid, which catches leaks and double frees for every kind of value;
  - AddressSanitizer, Valgrind and UBSan over the C unit tests;
  - when the change reaches the code they check: AddressSanitizer and UBSan over the `.ae` programs (ASan leaves out a listed few that its own instrumentation would defeat, each with its reason), ThreadSanitizer and the fuzzers.
- **Where the work is.** [Issues](https://github.com/aether-lang-dev/aether/issues) is the roadmap. Each change is a pull request that closes its issues, with a test that failed before it.

## Contributing

New contributors are welcome, and the way in is written down:

- [CONTRIBUTING.md](CONTRIBUTING.md#your-first-contribution) goes from a fresh clone to an opened pull request in seven steps, and says how changes are judged here.
- [`good first issue`](https://github.com/aether-lang-dev/aether/issues?q=is%3Aissue+is%3Aopen+label%3A%22good+first+issue%22) lists tasks that need no deep knowledge of the compiler, each with the files to read and how to test it.
- [Discussions](https://github.com/aether-lang-dev/aether/discussions) is the place for questions, ideas and what you built.
- [docs/architecture.md](docs/architecture.md) explains how the compiler and runtime fit together.

The areas with the most to do are the standard library, the tools (`ae`, the language server, the formatter), the documentation and examples, and the runtime's performance.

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
