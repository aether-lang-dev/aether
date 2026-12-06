<!-- Cross-reference: Rux vs. Aether. -->
<!-- Lifted from issue #581 (with its comments) so the notes live next to the code; see #3921. -->

# Rux comparison rollup

> **Status:** Research notes, not a roadmap. Moved from issue #581, opened by Paul Hammant on 2026-05-30; the issue's comments follow the body, in order. Anything here not since shipped is a candidate, not a commitment.

Rollup of a comparison between Rux (`rux-lang/Rux`, v0.2.2, May 2026) and Aether, plus an assessment of which Rux ideas are worth pulling into Aether. Filed for visibility / triage — most line items are small and ergonomic; there is no big feature to lift.

## TL;DR

Aether leads Rux on essentially every axis that matters (compile-to-C backend, RAII-via-codegen memory model, actors, capability/sandbox story, stdlib breadth, FFI/embedding). Rux is early-stage: structs/enums/interfaces/slices/tuples and a package manager have just landed; the stdlib is `Std::Io` + `Std::Memory`; concurrency, memory safety, and an optimizing backend are all still ahead of it. The realistically actionable takeaways are small.

## Rux vs Aether — high-level

| Dimension | Aether | Rux |
|---|---|---|
| Backend | Transpiles to C; inherits the C optimizer | Custom C++ compiler → own LIR → own asm emitter → bespoke `.rcu` + custom linker. No LLVM. |
| Maturity | Production-shaped; real downstream users (avn, aether-ui, aeb) | v0.2.2, "under development"; their own gap analysis rates most domains 5–15% ready |
| Memory model | Ref-counted / arena, RAII-via-codegen | Raw `*T`/`&T`, manual C-style; no borrow checker, no RC, no lifetimes |
| Concurrency | Erlang-ish actors (`send`/`receive`, declared message types) | None yet — no async, no threads, no atomics |
| Defining feature | Capability sandboxing (`--emit=lib` + `--with=`, `hide`/`seal except`, LD_PRELOAD grant list) + closure-DSL "config is code" | No defining differentiator yet |
| FFI / hosting | ABI-stable `aether_<name>` exports; auto-gen ctypes/Panama/Fiddle SDKs; hosts Lua/Python/Perl/Ruby in-process | `extern` FFI in examples; no embedding story |
| Syntax flavor | Go-ish (`func_name(x: int) -> int`), `import mod (*)` glob | Rust-ish (`func`, `let`/`var`, `&mut`, `match`, `Std::Io::PrintLine` paths, `#[attr]`) |
| Platforms | Linux/macOS/Windows mature | Linux + FreeBSD hosts new in 0.2.2; macOS output x86-64-only (Rosetta on Apple Silicon) |

## Worth considering for Aether

1. **Width-explicit `bool`/`char` types with non-counter-shifting aliases.** Rux's type model has `Bool8/16/32` and `Char8/16/32` with `bool = bool8` and `char = char32` as aliases. The `char = char32` default (a char is a Unicode scalar by default, drop to `char8` for byte work) is the interesting call. This intersects a known Aether footgun — the `string_concat` NUL-truncation / "char is a byte vs a codepoint" confusion. Worth prototyping as a **type-level** clarification of what we currently patch around at runtime. **This is the one I'd actually build first.**

2. **Per-target dependency tables in the manifest.** Rux's `Rux.toml` carries `[target.<triple>.dependencies]`. Aether's capability story is per-build (`--with=`), but we have no declarative per-target dep manifest — that lives in `aeb`. Clean precedent if aeb ever needs "this dep only on Windows / only when `--with=net`."

3. **Scaffold-by-package-type, incl. a `Source`-only type.** Rux's `ScaffoldPackage` distinguishes Executable / SharedLibrary / StaticLibrary / **Source-only** and scaffolds different layouts. A `Source`-only package maps cleanly onto our "config is code" case — a `.ae` meant to be `ae run`, not built. Cheap; fits our model. (Aether's `--emit=exe|lib` is only a *compile* flag today.)

4. **Adopt the domain-organized ✅/🚧 gap-analysis doc format.** Not a language feature, but Rux's `docs/rux_gap_analysis.md` + `rux_code_examples.md` (compiles-today vs won't-compile, per systems domain) is an excellent artifact — the same "concrete downstream spec" discipline we value (`patch_json_plan.md`, `stdlib_wish.md`) turned inward and domain-organized. Worth stealing the *format* for `docs/next-steps.md`.

## Aether already has a better version — do NOT copy

- **Built-in package manager** (`rux install/list/update`). We deliberately put this in `aeb`, outside the compiler. Rux baking it into the compiler is what their own gap analysis flags as immature (no lockfiles, no PubGrub). Our split is better.
- **FFI / `--emit=lib`.** Our ABI-stable `aether_<name>` + auto-gen SDKs is far ahead.
- **`match` / data-carrying enums / generics.** In Rux these are explicitly marked won't-compile-yet. We already pattern-match `[h|t]`.
- **Custom native backend** (`.rcu`, hand-rolled asm/linker). This is Rux's biggest self-identified risk. Compile-to-C is the correct bet — emphatically don't copy.

## Skip — gaps in Rux, not features

Concurrency (Rux has none; we have actors), memory safety model (Rux raw-pointer C-style; we have RAII-via-codegen), stdlib breadth (Rux is `Std::Io`+`Std::Memory`; we have fs/net/http/json/os), capabilities/sandbox (Rux has none). All places Aether leads.

## Proposed next step

Prototype item (1) — `char8` vs `char32` scalar-vs-byte type clarity — since it intersects a real, documented Aether footgun. Items (2)–(4) are low-effort ergonomic follow-ups.
