<!-- Cross-reference: Wyzer vs. Aether. -->
<!-- Lifted from issue #1460 (with its comments) so the notes live next to the code; see #3921. -->

# Wyzer comparison rollup — choreographic programming, and location-typed actor refs as the piece worth taking

> **Status:** Research notes, not a roadmap. Moved from issue #1460, opened by Paul Hammant on 2026-08-08; the issue's comments follow the body, in order. Anything here not since shipped is a candidate, not a commitment.

Rollup of a comparison between Wyzer (`Wyzer-Lang/Wyzer`, surveyed at the in-tree snapshot `../wyzer/`, HEAD `2fb83ca`, 2026-08-07) and Aether, plus an assessment of which Wyzer ideas are worth pulling in. Filed for visibility / triage.

Unlike the Rux rollup (#581), this one **does** contain a big idea worth taking seriously: **choreographic programming**. Most of the rest of Wyzer is far behind us and not worth copying.

## TL;DR

Wyzer is early (~5,100 LOC of OCaml, ~62 test programs, no CI, no `Vec`/`HashMap`/`std::net` yet) but it is built around a genuinely novel idea we have no answer to: **declare the machines, write one program, let the compiler split it and insert the network calls** — with location carried in the type system so cross-machine data can't be silently used locally.

The actionable takeaway is **not** "build choreography." It is **one specific piece**: location-typed values, which is a natural extension of the session-protocol work already proposed in #385.

## Wyzer vs Aether — high-level

| Dimension | Aether | Wyzer |
|---|---|---|
| Backend | Transpiles to readable C; inherits the C optimizer; runs anywhere with a C compiler | LLVM IR (`lib/codegen.ml`) + a tree-walking interpreter (`lib/eval.ml`) |
| Implementation | C (~7k LOC compiler, ~42.5k runtime+std) | OCaml (~5.1k LOC total) |
| Maturity | Since 2025-03, 3,234 commits, real downstream users (avn, aether-ui, aeb) | ~months old, 10 PRs |
| Memory model | Manual + compiler-inserted heap tracking, `defer` | **Perceus** refcounting with in-place reuse when uniquely owned |
| Concurrency | Actors (`spawn`/`receive`/`!`/`?`), in-process | Choreographic roles; `std::thread` not implemented yet |
| Defining feature | Capability sandboxing, C interop/embedding, compile-to-C portability | **Choreography**: `role @Server` / `role @Sensor`, endpoint projection, location-typed values |
| Stdlib | 69 `std` + 6 `contrib` modules | 5 working (`io`, `math`, `time`, `process`, `string`); `fs`/`net`/`collections`/`thread` unchecked in their TODO |
| Tests / CI | 984 `.ae` programs + C unit suite; 23-job matrix (Linux/macOS/Windows/FreeBSD/RISC-V/WASM/Cortex-M4, valgrind, ASan) | 62 `.wyz` files; no CI |

## The one idea worth taking: location-typed values

Wyzer's choreography rests on three parts. Only the middle one is worth lifting on its own.

1. **Role declarations + endpoint projection** — `role @Server;` at the top, `fn get_temperature() @ Sensor`, and a compiler pass (`lib/projection.ml`, 241 LOC) that strips the AST per role behind a `--role` CLI flag. Interesting, but it presumes a whole-program, single-file world that doesn't match how Aether programs are built.

2. **Location in the type system.** ⭐ If the `Sensor` returns a `u32`, its type is `u32@Sensor`, and using it on the `Server` requires an explicit `transfer()`. Functions with no role annotation infer as `Poly` and are guaranteed not to touch node-specific globals. **This is the part with real value independent of the rest**, and it maps onto Aether directly: today an `actor_ref` says *what messages exist*, and #385 proposes adding *when each is legal*. Neither says *where the actor is* — so nothing stops code treating a remote actor's reply as a local value, which is precisely the bug class that bites when actors stop sharing an address space.

3. **Implicit RPC on plain function calls.** Calling a `@Sensor` function from `@Server` silently becomes a network round-trip. I'd argue **against** copying this: it hides latency and failure behind syntax that looks free, which is the classic distributed-systems footgun (cf. Waldo's *A Note on Distributed Computing*). Aether's explicit `!` / `?` is the better default — the send is visible.

### Why this fits #385, not a separate feature

#385 already proposes protocol state on an actor reference (`actor_ref<FileWriter>`, rejecting `Write` after `Close`). Location is the same kind of compile-time annotation on the same type:

- **#385 answers:** is this message legal *now*?
- **Location answers:** is this value safe to use *here*?

Both are analyses over sends through typed references; both want the same escape hatches for dynamic refs and FFI. Designing them together seems much cheaper than bolting location on later, and it would give the three open distributed-actor proposals (#423 ephemeral identity, #424 downhill load balancing, #426 reliable byte streams) a type-level foundation they currently assume but don't have.

**Suggested scope if pursued:** a design spike only — no implementation commitment. Concretely: can an `actor_ref` carry a location parameter (`local` / a named node / `any`), can the compiler reject using a remote reply as a local value without an explicit materialization step, and does that stay readable next to existing `spawn`/`!`/`?` code. If the answer to any of those is ugly, the idea dies cheaply.

## Also worth a look (smaller)

- **Perceus refcounting with in-place reuse.** Wyzer gets no-GC automatic memory management *and* in-place mutation when the refcount is 1. Not a realistic swap for Aether's model at this stage, and it would collide with the "runtime stays C" line — but the *in-place-when-unique* optimization is worth knowing about as a codegen idea. Reference: `lib/perceus.ml` (188 LOC) is small enough to read in one sitting.
- **Compile-time-checked physical transport.** `role @Sensor { transport: "I2C", address: 0x48 }` — declaring the hardware channel in the role and having the compiler verify it. We have nothing like this; it's a neat fit for an embedded story given we already build for Cortex-M4.

## Aether already has a better version — do NOT copy

- **Backend.** LLVM buys optimization for free, but compile-to-C is why we run on FreeBSD, RISC-V, WASM and Cortex-M4 from one codebase. Don't re-litigate.
- **Stdlib, FFI, testing, CI.** Not close, and not the interesting part of the comparison.
- **Implicit RPC.** See above — actively worse than explicit `!`/`?`.

## Caveats on this survey

Assessed from Wyzer's docs, `TODO.md` checkboxes, and source layout — **not** by building or running it. TODO checkboxes can lag reality in either direction. Two specifics worth verifying before leaning on anything here: `std::net` is unchecked in their TODO, and "export physical standalone binaries for projected nodes" is also unchecked — so the choreography feature appears to be real in the type system and projection pass but **not yet end-to-end over a real network**. The idea is the valuable part, not the implementation.

Companion doc following the `docs/cross-references/` convention to follow if this is worth keeping discoverable.

---

## Follow-up, 2026-10-01 (Paul Hammant)

Re-surveyed against a fresh (full-depth) clone of Wyzer: master HEAD `5a78162`, 2026-08-22, plus the `rewrite` branch via the API. Aether side is `main` at 0.749.0. Three things to report: the implementation is about to be discarded, the one idea is stronger than the body says, and it has grown in a direction that bears on #385.

## 1. The implementation is going away; the ideas are the deliverable

Nine commits since the `2fb83ca` snapshot, all README/CONTRIBUTING plus "compiler bug fixes, Thank you HN!" (so it got a Hacker News wave). LOC is unchanged at 5,055, still 59 test programs, still no CI, 4 contributors, last push 2026-08-30. The last master commit message ends "i should do a rewrite at this point", and the `rewrite` branch (one commit, 2026-08-30) replaces the README with "Wyzer will undergo its 3rd rewrite with a newer memory model."

So this is not a codebase to re-survey; the choreography pass may not survive the rewrite. What is durable is the design writing, which has grown a lot: `SPEC_SHEET.md` (520 lines, with typing rules), `DESIGN.md`, `ABI_SPEC.md`, and an 11-chapter `docs/`. If we want the ideas discoverable, the companion `docs/cross-references/wyzer.md` the body mentions is worth writing **now**, from this snapshot, before the source it cites disappears. (`docs/cross-references/` has eight siblings; no Wyzer one yet.)

## 2. The ⭐ idea is stronger than described: location **plus linearity**

The body said location typing was "real in the type system" but was assessed without running anything. Reading the typechecker and the test programs:

- **The wall is enforced.** `E006 role_mismatch`; `typechecker.ml:383`: "Cannot access variable %s belonging to role %s from role %s". `choreo_fail.wyz` (reading a `u32@Server` global from `@Client`) is a type error.
- **Role-typed values are linear.** `transfer` *consumes* the value (`E001 var_consumed`). `data_race_test.wyz`: assigning to `my_data` after `transfer(my_data, Client)` is a type error. `choreography_test.wyz`: using `msg` after passing it to a `u32@Server` parameter is a type error. A function that ends, or returns early, holding an unconsumed linear value is an error too.

The spec's framing (`SPEC_SHEET.md` §3.1, rule `T-Var-Lin`): "when you use a linear variable, it is removed from the context … We use this same idea for checking memory, roles, and interrupt safety. This is the main rule that makes Wyzer safe."

That is a sharper proposition for Aether than "location on a type". In our terms: **use-after-send**. In-process, string payloads are deep-copied so the sender's copy stays valid, but a `ptr` payload above the ~256-byte zero-copy threshold is shared, and nothing today stops the sender touching it after `w ! Msg { buf }`. That is Wyzer's `data_race_test` without any network. A linear-on-send rule for pointer payloads is checkable now and is the in-process half of what location typing would give later.

## 3. "Knowledge of Choice" is #385's branch-joining problem, solved

New since the snapshot: `branch_sync_test.wyz` / `branch_sync_pass.wyz` / `knowledge_of_choice_test.wyz`. If one arm of an `if` on `@Server` does `transfer(.., Client)` and the other arm doesn't, the Client would block forever waiting for a value that never comes; Wyzer rejects the asymmetric `if` at compile time, and when projecting a branch whose condition belongs to another role it injects a send/recv of the branch decision. #385's follow-up list has "protocol state joining across `if`/`match` branches" as an open item. This is that item, with a worked failure mode (asymmetric transfer = deadlock) and evidence it can be rejected statically. Worth citing there.

## 4. "Role" has generalised from *machine* to *memory domain*

Three roles now exist that are not nodes:

- **`C` is a role.** `extern fn write_file(path: str@C) @ C`; the caller writes `write_file(transfer(my_file, C), ...)`. The FFI boundary is modelled as a location, so passing a native value to C without an explicit crossing is a type error. `ABI_SPEC.md` §6 spells the ownership rule (borrow for the call's duration; C must copy to retain).
- **`ISR` is a role.** `interrupt_test.wyz`: `main` reading `rx_buf@ISR` is rejected; handlers must be `@ ISR`.
- **`Compiler` is a role.** `transfer(expr, Compiler)` evaluates at compile time (`comptime.ml`, 126 lines, folds the value back into the AST).

Aether already has all three boundaries, each with its own rule set: the extern boundary (`@extern`, `*Struct as`, string auto-unwrap, and the pitfalls list in `docs/c-interop.md`), `@c_callback` handlers, `when defined` for compile-time. I'm **not** proposing to unify them. But for the design spike it is the right question to ask once: is "where is this actor" a one-off parameter on `actor_ref`, or an instance of a general "which memory domain owns this value" annotation that the extern boundary would also benefit from? The answer may well be "one-off, keep it small", and that is fine; it should be a decision rather than a default.

## 5. What has changed here

- **#385 was reshaped yesterday** into stage 1 (reject a send the target has no arm for, using the `ActorRef<T>` element type that `spawn` already produces) and stage 2 (protocols). That gives location a concrete attach point the body only assumed: the same `element_type` lookup. Stage 1 has no location semantics, and should not grow any; it just means the type is there to annotate.
- **#426 was narrowed** to credit-windowed in-process streams, because there is no remote actor transport in Aether either. #423 / #424 are untouched (0 comments). So of the three "distributed" proposals, none currently needs location; the in-process use-after-send rule (§2) is the only piece with a customer today.
- `std.actors` (name → ref registry, BEAM `register`/`whereis` style) is location-less by design and would be the natural place a node name later lives.

## Still true, confirmed rather than assumed this time

- **No network.** The "transport" is `wyzer_ipc_send` writing `/tmp/wyzer_ipc_<role>` and the receiver polling the file every 10 ms (`wyzer_runtime.c`). `projection_test.wyz` says "we haven't implemented networking yet". `TcpListener`/`TcpStream` remain unchecked in `TODO.md`.
- **Don't copy implicit RPC** (unchanged argument; DESIGN.md itself cites Ada's Distributed Systems Annex as the cautionary precedent for a distribution story that only works if every participant speaks the one language, which cuts the same way).
- **Perceus**: DESIGN.md now states cycles simply leak, no cycle collector, as a deliberate trade. Still not a swap for our model; still a good read on in-place-when-unique.
- The test "harness" is an AST dumper (`test_dump.ml`); the `*_fail.wyz` programs exist but nothing asserts they fail. "Tested" above means a test file exists, not that CI checks it.

## Revised scope for the design spike

Keep "spike only, no implementation commitment", and add two concrete checks to the three in the body:

4. Can the compiler reject use-after-send of a `ptr` payload in-process (the linear-on-send half), and does that stay readable next to existing `!` code?
5. Does protocol-state joining across `if`/`match` (#385 stage 2) want Wyzer's "both arms must make the same transfers" rule, and can it be phrased without roles?

If 4 is ugly, the location idea is probably ugly too, and we find out without touching distribution.

Assessed from source, docs and test programs, not by building Wyzer. The body's snapshot reference (`2fb83ca`) and the comparison table are now stale (Aether: 5,065 commits, 85 `std` + 12 `contrib`, 1,238 `.ae` tests); I can refresh it if wanted.
