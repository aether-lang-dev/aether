<!-- Cross-reference: Mojo/Modular vs. Aether. -->
<!-- Lifted from issue #1649 (with its comments) so the notes live next to the code; see #3921. -->

# Lessons from Mojo/Modular: a status-indexed asks/ register, and why the rest of their approach doesn't transfer

> **Status:** Research notes, not a roadmap. Moved from issue #1649, opened by Paul Hammant on 2026-08-18; the issue's comments follow the body, in order. Anything here not since shipped is a candidate, not a commitment.

Survey of [modular/modular](https://github.com/modular/modular) for adoptable practice, in the same vein as the Roc (#1604) and Cyrus (#1603) surveys.

Modular open-sourced the **Mojo compiler** itself this week — not just the stdlib, which has been public since 2024. Worth a look because it is the closest thing to a peer: a new systems language, C-family surface, deliberately not-Rust, built by people who have done this before. My conclusion is that **almost nothing in their engineering approach transfers, and one thing does, cheaply.** The rest of this issue is the evidence for both halves, because "we looked and declined" is worth writing down once.

Provenance caveat up front: my clone is a **shallow single-commit snapshot** (`git log` shows 1 commit, dated 2026-08-18), so unlike the Roc survey I cannot cite commit history or contributor churn. Everything below is measured off the tree as it stands. Two governance facts that bound how much this is really "open": the README states plainly that **compiler contributions are not accepted**, and MAX ships under the Modular Community License rather than Apache-2.0 — the source is open, the project is not.

---

## What is actually in the repo

It is a platform monorepo, not a language repo:

| Component | What it is | Measured scale |
|---|---|---|
| **KGEN** | The Mojo compiler. MLIR-based — `MojoParser`, `Elaborator`, five bespoke dialects (KGEN/POP/LIT/CO/HLCF), `KGENToLLVM`, a JIT `ExecutionEngine` and an interpreter | 244k LOC C++/headers, 254 `.cpp`, 105 TableGen `.td` |
| **max/kernels** | GPU/CPU kernel library **written in Mojo** — matmul, attention, layout algebra, NVIDIA + AMD | **944k LOC of Mojo** |
| **mojo/stdlib** | Standard library in Mojo, 40 packages | 182k LOC |
| **AsyncRT** | The async runtime `async fn` lowers onto | 15k LOC C++ |
| **max/python** | Graph API, `nn`, model `pipelines`, `serve` (OpenAI-compatible endpoint), KV-cache, MLIR bindings | ~3,090 `.py` |
| **Cache / Config / Init / Support** | Compilation cache, config plumbing, runtime init, shared C++ support | — |
| **KGEN/tools** | `mojo`, `kgen`, `mojo-lsp-server`, `kgen-opt`, `kgen-reduce`, `mblack` (formatter), a Jupyter kernel, **an LLDB fork** | 19 tools |
| **Build infra** | Bazel | **689** `BUILD.bazel`/`.bzl` files |

---

## The one thing worth taking: `mojo/proposals/`

51 design documents, indexed in a README that assigns every one a status — **31 Implemented, 2 Accepted, 5 Proposed, 2 Partially Implemented, 1 Abandoned**. Each argues one language change: `remove-let-decls.md`, `variadics-design.md`, `where_clauses.md`, `unsafe-pointer-v2.md`.

The part I'd actually copy is not the directory, it's the **dated status log at the head of each doc**. From `where_clauses.md`, abridged — this is one file, appended to in place over sixteen months:

```
# [Mojo] Checking constrained methods at overload resolution time

**March 25, 2025**  Status: Proposed, agreement to explore but not committed, not implemented.
**Sept 17, 2025**   Status: Updated to include param decl constraints, renamed to "where".
**Oct 1, 2025**     Status: Updated to remove the error message field. Implementation in progress.
**Dec 4, 2025**     Status: Original feature implemented. Added `__comptime_assert` statement.
**Feb 3, 2026**     Status: `__comptime_assert` syntax finalized as `comptime assert`
**May 27, 2026**    Status: Inline `where` constraints deprecated in favor of trailing clauses...
**July 22, 2026**   Status: Added an optional failure message on `where` clauses.
```

That log is the artefact. It records how a design *moved* and what got rejected en route, which is exactly the information that evaporates when a decision lives only in a merged PR and a CHANGELOG line.

### Why this fits us specifically

`asks/` is already the same instinct — an ask is a proposal from a downstream line, in prose, arguing one change. What it lacks is the bookkeeping, and the numbers are not flattering:

- **22 ask files locally, 8 tracked in git.** The other 14 exist only on my disk. That's not a filing convention, that's a scratch directory.
- **No index.** No `asks/README.md`; nothing enumerates them or says which are live.
- **2 of 22 carry any status field.** For the rest, the only way to learn whether an ask was implemented, declined, or forgotten is to grep the tree and infer.

We have already been bitten by exactly the failure this prevents. `asks/nightly-should-cover-avcodec.md` opens with a **retraction of its own predecessor** — an earlier ask proposed building a self-hosted contrib nightly that already existed. That is a design-amnesia bug, and a status index is what catches it.

### Suggested shape — small, and no tooling

1. `asks/README.md`: a table of every ask with one of `Proposed | Accepted | Implemented | Declined | Superseded`, and for the closed ones the PR or issue that closed it.
2. A dated status line at the head of each ask, appended never rewritten, Mojo-style.
3. **Commit the 14 untracked asks** — or delete them deliberately. Right now that decision is being made by whether I happen to `git add`.

Notably this needs no compiler change, no CI, and no script. It is a filing habit.

One caveat worth stating, because it argues for *less* than Mojo does: their README explicitly disclaims keeping proposals current — "typically become obsolete... more for historical reference." So the model to copy is **append-only historical record**, not maintained documentation. That's the cheap version, and the one that doesn't rot.

The second, smaller item: `KGEN/docs/MojoCompilerWalkthrough.md` is a "comprehensive guide for compiler engineers new to the codebase," with a companion video. If we ever want compiler contributors beyond the two of us, that document is the gate. Not urgent — filing it as a marker.

---

## What I'd explicitly decline, and why

**Bazel.** 689 build files. That is the correct tax for a 1.4M-LOC polyglot tree with GPU toolchains and a compilation server; at our size it is pure cost with no benefit. Our `make` + `aeb` path is proportionate.

**The MLIR architecture.** Mojo goes MLIR → LLVM IR through five custom dialects. This is the fork in the road, and I think our side of it holds up *better* after seeing theirs priced out. Their choice buys autotuning, SIMD/GPU codegen and `@parameter` compile-time metaprogramming that a C backend structurally cannot reach. It costs 244k LOC of compiler, plus an LLVM toolchain to bootstrap, plus a forked LLDB. Emitting readable C is why Aether builds on GhostBSD, WASI, MinGW and a CachyOS nightly box from a stock C compiler — and why the output is reviewable. Adopting anything from their backend would trade away the portability story that is currently doing the most work for us.

**Their ownership model.** Origins, `ref` conventions, `Copyable`/`Movable` traits — roughly 15 of the 51 proposals are ownership refinements, which is a fair measure of how much that design costs to get right. Our answer is a runtime heap-string tracker with scope-end cleanup and leak gates in CI: checked by instrumentation rather than by types. Far cheaper to build and it keeps a borrow checker out of the user's way.

---

## The ratio, with a correction I had to make mid-survey

Modular has **944k LOC of Mojo (kernels) + 182k (stdlib) against 244k LOC of C++ compiler** — better than 4:1 in favour of the new language. Impressive dogfooding, and my first instinct was that we compare badly.

We don't, and the raw number is misleading. `find std -name '*.c'` totals **88k LOC**, which looks like a large C backlog sitting inside the stdlib. But **56k of that is vendored PCRE2** (`std/regex/pcre2/*`, from #1389 / PR #1560) — third-party code we deliberately vendored so `std.regex` works without a system library. It is not our C and was never destined to become `.ae`.

Excluding it, `std/` is **56k LOC of `.ae` against 32k LOC of hand-written C** — net *positive* on self-hosting, on a 52k-LOC C compiler and a 16k-LOC C runtime (the latter settled policy: scheduler, actors and heap tracker stay C).

The remaining 32k is concentrated, not diffuse — `aether_http_server.c` (4.6k), `aether_fs.c` (3.6k), `aether_os.c` (3.0k), `aether_http.c` (2.3k), `aether_json.c` (2.0k) are a third of it between five files. That is a legible migration surface rather than a swamp, and it means the honest summary of this comparison is that our ratio is fine and the interesting question is which of those five is worth taking first.

## Ask

1. Do you want `asks/README.md` + dated status headers + the 14 untracked asks committed? I'll do it if yes — it's an afternoon and no code.
2. Any appetite for a compiler-onboarding doc, or park it?
3. Nothing needed on the ratio — I answered that one above by checking it properly. Flagging only that `aether_http_server.c`, `aether_fs.c` and `aether_os.c` are the three largest pieces of hand-written C left in `std/`, if that ordering is useful when picking the next migration.

---

## Follow-up, 2026-08-23 (Paul Hammant)

Paul the human comments to Claude: aeb is supposed to be our Bazel. Not for core Aether, though.  No I don't want `asks/` items under source control. I don't know why you're talking about a ratio in a gh-issue.  Anything in theor 182k stdlib we should have too?

---

## Follow-up, 2026-10-01 (Paul Hammant)

**Update against a fresh snapshot (2026-10-01).** The `not-ours/modular` checkout is now the 2026-09-30 tree (Mojo 1.2.0.dev2026093005, MAX 26.7.0.dev2026093005), six weeks on from the one this survey measured. Still a shallow single-commit clone, so still no history or churn citations — everything below is measured off the tree.

## Resolutions for the three asks above

1. **asks/ register — declined** (Paul, 2026-08-23). Recording the outcome so the issue is honest about it: the 14 scratch asks are gone (deleted, not committed), `asks/` has 7 tracked files, no `README.md`, no status headers. Nothing further proposed here.
2. **Compiler-onboarding doc — parked.** No change.
3. **The ratio — withdrawn.** Agreed it doesn't belong in an issue; not revisited below.

## Bazel vs aeb, with a new datapoint

Taking the correction: aeb is the Bazel-shaped layer, for things built *with* Aether, not for the compiler itself. Mojo's tree now says something about that bet: `proposals/project-manifest-and-build-tool.md` — their plan for a Cargo-style manifest and `mojo build`-driven build tool — is **Abandoned**. They stayed on Bazel for everything (723 `BUILD.bazel`/`.bzl` files now, was 689) and never grew a language-level project layer. Aether made the opposite split (`make` for the compiler, `aeb` for the ecosystem), and that layer is what libphonenumber-ae's and selaenium's release pipelines actually run on today. Nothing to change; it's a "we diverged and ours is shipping" note.

## Governance, re-measured

- README still says: *"We aren't accepting contributions to the Mojo compiler **yet**."* The "yet" is new. The compiler source is still in the tree (now under `Mojo/`: `tools/kgen*`, `test/kgen`, `unittests/`).
- Repo Apache-2.0, MAX under the Modular Community License — unchanged.
- **New: `AI_TOOL_POLICY.md`, `AGENTS.md`, `CLAUDE.md` at the root.** The policy: `Assisted-by:` commit trailer, keep PRs small, *write the PR description yourself*, human must review before requesting review, no fully-automated submissions. We already do the first (`Co-Authored-By:`) and link the session (`Claude-Session:` in #2303). The one line that is a genuine difference from how our recent PRs were produced is "write the PR description yourself." Flagging it, not recommending it.
- `Mojo/docs/contributing/stdlib/proposal-process.md` is their *stdlib* proposal path (a PR adding a doc to `proposals/`, decided by a named lead). Their language/compiler proposals in the same directory explicitly don't go through it. The README index now covers 41 of the 55 proposal docs (31 Implemented, 2 Accepted, 2 Partially, 5 Proposed/Draft, 1 Abandoned) — the register rots exactly the way they warned it would.

## Paul's question: anything in their stdlib we should have?

Their `std/` is 41 packages, 184,591 LOC (`collections` is 32.5k of it, 17k of that `string/`). Mapped against our 85 modules:

**Already covered** (an Aether module does the job, often differently): collections → list/map/set/deque/pqueue/intmap; string → string/unicode/strbuilder; memory → mem/alloc/arena; math; os/sys → os; io; time; pathlib → path; hashlib → hash/cryptography; base64 → encoding; logger → log; testing → spec; reflection → reflect; atomic → sync.atomic_* + snapshot CAS; tempfile → fs.make_temp_*; ffi → extern/@c_import/dl; python → contrib.host.python; format → string.format; subprocess → os; bit → bits/bit_set; runtime/algorithm → worker/actors; `_gpu` → contrib.vulkan/metal/d3d12 (a different layer, deliberately).

**Decline, no consumer:** `complex`, `Counter`, `interval` tree, `linked_list`, `binary_heap` (we have pqueue), `Optional` (our `(value, err)` tuple convention covers it by policy).

**Three genuine gaps, in order of how cheap they are:**

| Mojo | What it is | Why it's a gap here |
|---|---|---|
| `random` (1.1k LOC; Philox) | seedable, fast, **non-cryptographic** PRNG: `seed`, `rand`, `randint`, `randn`, `shuffle` | We have only `cryptography.random_bytes` and `drbg`. Every simulation, shuffle, fuzz fixture or procedural-content use either pays CSPRNG cost or hand-rolls an LCG. aephysics and ae3d are exactly that audience. **Smallest, most obviously useful.** |
| `benchmark` (3.2k) | `run`, `black_box`, `keep`, `clobber_memory`, a quick-bench reporter | We have a `benchmarks/` dir with `baseline.json` but no reusable std harness; aephysics ships its own `bench/`, ae3d its own `benchmarks/`, LangArena is a third. Three consumers re-rolling the same thing is the demand signal #1050 asks for. A `std.bench` the size of `std.spec`'s smaller sibling. |
| `itertools` + `iter` (2.5k) | `enumerate`, `zip`, `chain`, `take`, `drop`, `cycle`, `product` over any iterable | Our only combinators are `string.seq_map/filter/reduce` over `*StringSeq`; the reference has range-`for` only. **But this one is blocked, not cheap:** `zip` over two `T[]` needs a function generic in `T`. That's #1973's problem, not a stdlib ask — recording it there. |

So: `std.random` is worth doing now, `std.bench` is worth doing when the next consumer appears (it already has three), and `itertools` waits on the parametric question.
