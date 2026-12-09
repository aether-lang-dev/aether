# Aether documentation

Start with **Learn**, in order. The other sections are for when a task
needs them. Every page in this folder is listed here, and a test
(`tests/integration/docs_index`) fails when a new one is not, or when a
link here no longer leads to a file.

## Learn

- [Getting started](getting-started.md): install, a first program, a project, the `ae` command
- [The path through the examples](../examples/README.md): one idea per file, checked by CI
- [The tutorial](tutorial.md): the path in prose, with mistakes and exercises in every chapter
- [Build a service](build-a-service.md): one program from an empty directory to a tested, sandboxed release build
- [Coming from Go, Rust or Erlang](coming-from-go-rust-erlang.md): what maps and what does not
- [Glossary](glossary.md): the words the other pages use

## Guides

**The language**

- [Memory management](memory-management.md): reference counting by the compiler, `defer` for handles
- [Closures and builder DSLs](closures-and-builder-dsl.md), and [closure lifetimes](closures-and-lifetimes.md)
- [Config IS code](config-is-code.md): a configuration file written in Aether, and [`ae help` for those files](cic-help.md)
- [DSLs without macros](dsl-without-macros.md), [`quote`](quote.md): a block handed over as a tree
- [Distinct types](distinct-types.md), [sequences](sequences.md), [named arguments and `select`](named-args-and-select.md)
- [Compile-time `when`](when-static-if.md), [compile-time evaluation](compile-time-eval.md), [contract folding](contract-folding.md)
- [Type inference](type-inference-guide.md), [multi-value returns](type-inference-multi-value-returns.md), [type annotation style](type-annotation-style-guide.md)
- [Edge cases](edge-cases.md): what is settled, and what only happens to be true

**Actors and the runtime**

- [Actor concurrency](actor-concurrency.md): the runtime guide
- [Structured concurrency](structured-concurrency.md), [`Isolated[T]` payloads](isolated.md)
- [Message tracing](message-tracing.md), [profiling](profiling-guide.md)
- [Runtime configuration](runtime-config.md), [per-process configuration](per-process-config.md), [the scheduler](scheduler-quick-reference.md), [NUMA](numa-support.md)
- [Allocators](allocators.md), [runtime optimisations](runtime-optimizations.md), [`ae pad` and struct layout](ae-pad.md)

**Networking**

- [HTTP server](http-server.md), [handler context](http-handler-context.md), [reverse proxy](http-reverse-proxy.md)
- [HTTP record and replay](http-vcr.md) (moved to its own repository)

**C and other languages**

- [C interop](c-interop.md), [`ae bindgen consts`](bindgen-consts.md)
- [Embedding Aether in C](c-embedding.md), [`--emit=lib` libraries](emit-lib.md), [caller info](lib-caller-info.md)
- [Aether as a configuration language for other languages](aether-embedded-in-host-applications.md), and [v2: namespaces and bindings](embedded-namespaces-and-host-bindings.md)
- [An Aether library in a SwiftUI app](swiftui-ios-app.md), [cross-compiling for iOS](cross-ios.md)
- [The GPU tier](gpu.md)

**Security and containment**

- [The containment sandbox](containment-sandbox.md): the threat model and each layer
- [`hide` and `seal except`](hide-and-seal.md)
- [Writing security-sensitive code](writing-security-sensitive-code.md)
- [The compiler trust boundary](compiler-trust-boundary.md), [release signing and provenance](release-signing.md)
- [Compared with Capsicum](aether_compared_to_capsicum.md)

**Tools, tests and builds**

- [Testing with `std.spec` and `ae test`](testing.md), [mutation testing](mutation-testing.md), [differential testing](differential-testing.md)
- [The formatter](formatter.md)
- [`#line`](line-directive.md): generated Aether that reports the file and line it came from
- [Packages](package-fetching.md), [the module system](module-system-design.md), [compiled module artifacts](compiled-module-artifacts.md)
- [The build system](build-system.md), [bootstrapping from source](bootstrap-from-source.md), [the install layout](install-layout.md)
- [Release binaries across glibc versions](release-glibc-portability.md)
- [Benchmarks](performance-benchmarks.md), and [the cross-language suite](../benchmarks/cross-language/README.md)
- [Docker images](../docker/README.md) for CI, WASM and embedded builds

## Reference

- [The language reference](language-reference.md)
- [The standard library reference](stdlib-reference.md), and the [standard library guide](stdlib-api.md)
- [The API reference, per module](api/index.html): generated from the std sources by `make docs`
- [The C aetherc emits](emitted-c.md)
- [Undefined behaviour](undefined-behaviour.md): each operation C leaves undefined, and what Aether does instead
- [Where Aether runs](targets.md): every target, and how far CI checks it
- [ABI policy](abi-policy.md): what a shipped library promises

## Design

Notes on decisions taken or proposed.

- [The ownership model](design/ownership-model.md): rules R1 to R4, which every change to how values are owned follows
- [Stdlib module pattern](stdlib-module-pattern.md), [std vs contrib](stdlib-vs-contrib.md)
- [`std.json` design](json-parser-design.md), [locale-independent float text](locale-independent-float-text.md)
- [Unifying `T?` and `(value, err)`](error-unification.md)
- [Aether and HCL](aether-vs-hcl.md)
- Roadmaps: [LiveView-lite](liveview-lite-roadmap.md), [`std.schema` projection](schema-projection-roadmap.md)
- Why Aether is built as it is: [the closure model](design/closure-lineage-and-runtime-tradeoffs.md), [parse, don't validate](design/parse-dont-validate-review.md), [Aether through Chlipala's lens](design/chlipala-lens.md), [the DSL as a rules engine](design/aether-dsl-as-a-rules-engine.md)
- Concurrency patterns: [a sharded actor map](design/sharded-actor-map.md), [a snapshot cell](design/snapshot-cell.md), [a concurrent cache benchmark](design/concurrent-cache-benchmark.md)
- [Everything in `design/`](design/), and [comparisons with other languages](cross-references/): surveys of C3, Fir, Flint, Zym, Bend and GoogleCloudPlatform/Aether, and research notes on Rux, Ring, Wyzer, Roc, Cyrus and Mojo
- [Asks](asks/): requests from projects built on Aether, each with its answer and the release that carried it

## Internals

- [Architecture](architecture.md): the compiler pipeline and the runtime, and why they are built so
- [A tour of the compiler](compiler-tour.md): one program through every stage, with the function at each step
- [CONTRIBUTING](../CONTRIBUTING.md): the first contribution, how changes are judged, where things are
- [AGENTS](../AGENTS.md): the same for a coding agent
